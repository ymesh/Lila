#include "geo/Debevel.h"

#include "core/Profile.h"
#include "geo/Attribute.h"
#include "geo/Ops.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <unordered_set>

namespace lila::geo
{
namespace
{
enum class Kind : uint8_t
{
    Main,
    Strip,   // a quad narrow enough to be part of a bevel strip
    Blocked, // removed by hand: never a bevel face
};

struct FaceInfo
{
    Kind kind = Kind::Main;
    bool forced = false;
    /** The opposite edge pairs of a strip quad: rails run along the bevel, rungs across it. */
    Index rails[2] = {kInvalid, kInvalid};
    Index rungs[2] = {kInvalid, kInvalid};
    int chain = -1;
};

/** One cross-section of a strip: the faces from one main face to the other. */
struct Chain
{
    std::vector<Index> faces;
    /** The edges crossed, faces.size() + 1 of them: front borders ends[0], back borders ends[1]. */
    std::vector<Index> rails;
    Index ends[2] = {kInvalid, kInvalid};
    bool blocked = false;
    bool forced = false;
    bool accepted = false;
};

/** The other face of a two-face edge, kInvalid on a boundary or non-manifold edge. */
Index across(const Mesh& m, Index e, Index f)
{
    if (!m.edgeValid(e) || !m.isManifoldEdge(e))
        return kInvalid;
    const Index c = m.edgeCorner(e);
    const Index a = m.cornerFace(c), b = m.cornerFace(m.cornerRadial(c));
    if (a == b)
        return kInvalid;
    return a == f ? b : b == f ? a : kInvalid;
}

double degreesBetween(const glm::dvec3& a, const glm::dvec3& b)
{
    return glm::degrees(std::acos(std::clamp(glm::dot(a, b), -1.0, 1.0)));
}

double median(std::vector<double> v)
{
    if (v.empty())
        return 0.0;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

double pointLineDistance(const glm::dvec3& p, const glm::dvec3& a, const glm::dvec3& b)
{
    const glm::dvec3 d = b - a;
    const double len2 = glm::dot(d, d);
    if (len2 <= 0.0)
        return glm::length(p - a);
    return glm::length(p - (a + d * (glm::dot(p - a, d) / len2)));
}

struct UnionFind
{
    std::vector<Index> parent;
    explicit UnionFind(Index n) : parent(n) { std::iota(parent.begin(), parent.end(), Index(0)); }
    Index find(Index p)
    {
        while (parent[p] != p)
            p = parent[p] = parent[parent[p]];
        return p;
    }
    void join(Index a, Index b)
    {
        a = find(a);
        b = find(b);
        if (a != b)
            parent[std::max(a, b)] = std::min(a, b);
    }
};

class Debeveller
{
public:
    Debeveller(const Mesh& m, const DebevelOptions& o) : m(m), o(o), info(m.faceCapacity()), normal(m.faceCapacity()) {}

    Mesh run(DebevelResult& r);

private:
    void classify();
    double turn(Index e, Index f) const;
    void buildChains();
    void walk(Chain& ch, Index start, Index rail, int id, std::vector<Index>& faces, std::vector<Index>& rails, Index& end);
    double width(Index f) const;
    bool convexAt(Index e, Index f, Index g) const;
    std::vector<Chain> split(const Chain& ch) const;
    bool valid(const Chain& ch) const;
    void findPatches();
    glm::dvec3 solve(const std::vector<Index>& points) const;

    const Mesh& m;
    const DebevelOptions& o;
    std::vector<FaceInfo> info;
    std::vector<glm::dvec3> normal;
    std::vector<Chain> chains;
    std::vector<uint8_t> removed; // accepted strip faces and corner patches
    std::vector<uint8_t> patch;
};

double Debeveller::turn(Index e, Index f) const
{
    const Index g = across(m, e, f);
    return g == kInvalid ? 0.0 : degreesBetween(normal[f], normal[g]);
}

void Debeveller::classify()
{
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            normal[f] = m.faceNormal(f);
    for (Index f : o.removeFaces)
        if (f < info.size())
            info[f].kind = Kind::Blocked;
    for (Index f : o.addFaces)
        if (f < info.size() && m.faceValid(f))
        {
            info[f].kind = Kind::Main;
            info[f].forced = true;
        }
    const double widest = o.maxWidth * (1.0 + 1e-6);
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        FaceInfo& fi = info[f];
        if (!m.faceValid(f) || fi.kind == Kind::Blocked || m.faceSize(f) != 4)
            continue;
        const std::vector<Index> cs = m.faceCorners(f);
        const Index e[4] = {m.cornerEdge(cs[0]), m.cornerEdge(cs[1]), m.cornerEdge(cs[2]), m.cornerEdge(cs[3])};
        const double t0 = std::min(turn(e[0], f), turn(e[2], f)), t1 = std::min(turn(e[1], f), turn(e[3], f));
        const double l0 = std::min(m.edgeLength(e[0]), m.edgeLength(e[2])), l1 = std::min(m.edgeLength(e[1]), m.edgeLength(e[3]));
        const bool short0 = std::max(m.edgeLength(e[0]), m.edgeLength(e[2])) <= widest;
        const bool short1 = std::max(m.edgeLength(e[1]), m.edgeLength(e[3])) <= widest;
        if (!short0 && !short1 && !fi.forced)
            continue;
        // Rungs cross the strip, so only a short pair can be them. When both pairs are short the rails are the pair
        // carrying the bevel's turn, and where neither turns (a flat chamfer cut in segments) the longer pair.
        int rails = short0 != short1 ? (short0 ? 1 : 0) : t0 > t1 + 1.0 ? 0 : t1 > t0 + 1.0 ? 1 : (l0 >= l1 ? 0 : 1);
        fi.rails[0] = e[rails];
        fi.rails[1] = e[rails + 2];
        fi.rungs[0] = e[1 - rails];
        fi.rungs[1] = e[3 - rails];
        fi.kind = Kind::Strip;
    }
}

void Debeveller::walk(Chain& ch, Index start, Index rail, int id, std::vector<Index>& faces, std::vector<Index>& rails, Index& end)
{
    Index cur = start, e = rail;
    end = kInvalid;
    for (int guard = 0; guard < 256; ++guard)
    {
        rails.push_back(e);
        const Index g = across(m, e, cur);
        if (g == kInvalid)
            return;
        FaceInfo& gi = info[g];
        if (gi.kind == Kind::Blocked)
        {
            ch.blocked = true;
            return;
        }
        if (gi.kind == Kind::Main)
        {
            end = g;
            return;
        }
        // A strip met side-on is a narrow face running the other way, such as the edge of a thin part: it ends the cross-section.
        if (gi.rails[0] != e && gi.rails[1] != e)
        {
            end = g;
            return;
        }
        if (gi.chain >= 0)
            return;
        gi.chain = id;
        faces.push_back(g);
        e = gi.rails[0] == e ? gi.rails[1] : gi.rails[0];
        cur = g;
    }
}

void Debeveller::buildChains()
{
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (info[f].kind != Kind::Strip || info[f].chain >= 0)
            continue;
        const int id = int(chains.size());
        Chain ch;
        info[f].chain = id;
        std::vector<Index> leftFaces, leftRails, rightFaces, rightRails;
        walk(ch, f, info[f].rails[0], id, leftFaces, leftRails, ch.ends[0]);
        walk(ch, f, info[f].rails[1], id, rightFaces, rightRails, ch.ends[1]);
        ch.faces.assign(leftFaces.rbegin(), leftFaces.rend());
        ch.faces.push_back(f);
        ch.faces.insert(ch.faces.end(), rightFaces.begin(), rightFaces.end());
        ch.rails.assign(leftRails.rbegin(), leftRails.rend());
        ch.rails.insert(ch.rails.end(), rightRails.begin(), rightRails.end());
        for (Index g : ch.faces)
            ch.forced = ch.forced || info[g].forced;
        ch.accepted = !ch.blocked && valid(ch);
        std::vector<Chain> parts;
        if (!ch.accepted && !ch.blocked && !ch.forced)
            parts = split(ch);
        if (parts.empty())
            chains.push_back(std::move(ch));
        else
            chains.insert(chains.end(), std::make_move_iterator(parts.begin()), std::make_move_iterator(parts.end()));
    }
}

/** Whether faces f and g fold convex at e, judged at the edge so concave faces (an L-shaped cap) don't mislead it. */
bool Debeveller::convexAt(Index e, Index f, Index g) const
{
    Index c = m.edgeCorner(e);
    while (m.cornerFace(c) != f)
        c = m.cornerRadial(c);
    const glm::dvec3 dir = m.position(m.cornerNextPoint(c)) - m.position(m.cornerPoint(c));
    return glm::dot(glm::cross(normal[f], normal[g]), dir) > 0.0;
}

double Debeveller::width(Index f) const { return 0.5 * (m.edgeLength(info[f].rungs[0]) + m.edgeLength(info[f].rungs[1])); }

/**
 * The bevels inside a cross-section that fails as a whole, such as two bevels with the narrow face of a thin part
 * between them. A face may only end a part when it is clearly wider than the part's own faces.
 */
std::vector<Chain> Debeveller::split(const Chain& ch) const
{
    std::vector<Chain> parts;
    const int k = int(ch.faces.size());
    auto endAt = [&](int i) { return i < 0 ? ch.ends[0] : i >= k ? ch.ends[1] : ch.faces[i]; };
    for (int i = 0; i < k;)
    {
        bool found = false;
        for (int j = k - 1; j >= i && !found; --j)
        {
            if (i == 0 && j == k - 1)
                continue;
            const Index a = endAt(i - 1), b = endAt(j + 1);
            if (a == kInvalid || b == kInvalid)
                continue;
            double inner = 0.0;
            for (int q = i; q <= j; ++q)
                inner = std::max(inner, width(ch.faces[q]));
            if ((i > 0 && width(a) < 1.5 * inner) || (j < k - 1 && width(b) < 1.5 * inner))
                continue;
            Chain part;
            part.faces.assign(ch.faces.begin() + i, ch.faces.begin() + j + 1);
            part.rails.assign(ch.rails.begin() + i, ch.rails.begin() + j + 2);
            part.ends[0] = a;
            part.ends[1] = b;
            if (valid(part))
            {
                part.accepted = true;
                parts.push_back(std::move(part));
                i = j + 2;
                found = true;
            }
        }
        if (!found)
            ++i;
    }
    return parts;
}

bool Debeveller::valid(const Chain& ch) const
{
    if (ch.ends[0] == kInvalid || ch.ends[1] == kInvalid || ch.ends[0] == ch.ends[1])
        return false;
    if (ch.forced)
        return true;
    double extent = 0.0, widest = 0.0;
    for (Index f : ch.faces)
    {
        extent += width(f);
        widest = std::max(widest, width(f));
    }
    if (extent > o.maxWidth * (1.0 + 1e-6))
        return false;
    // A narrow face met side-on ends a strip only when clearly wider than the strip's faces: corner patch faces are not.
    for (Index end : ch.ends)
        if (info[end].kind == Kind::Strip && width(end) < 1.5 * widest)
            return false;
    const glm::dvec3 a = normal[ch.ends[0]], b = normal[ch.ends[1]];
    const double fold = degreesBetween(a, b);
    // Past this the two faces nearly face away from each other: the sides of a thin part, not a rounded fold.
    if (fold < o.minAngle || fold > 170.0)
        return false;
    double turned = 0.0;
    glm::dvec3 prev = a;
    for (Index f : ch.faces)
    {
        turned += degreesBetween(prev, normal[f]);
        prev = normal[f];
    }
    turned += degreesBetween(prev, b);
    if (turned > fold * (1.0 + std::max(0.0, o.tolerance)) + 1.0)
        return false;
    int convex = 0, concave = 0;
    Index f = ch.ends[0];
    for (Index e : ch.rails)
    {
        const Index g = across(m, e, f);
        if (g != kInvalid && degreesBetween(normal[f], normal[g]) > 0.5)
            (convexAt(e, f, g) ? convex : concave)++;
        f = g;
    }
    return convex == 0 || concave == 0;
}

void Debeveller::findPatches()
{
    const Index nf = m.faceCapacity();
    patch.assign(nf, 0);
    const double widest = o.maxWidth * (1.0 + 1e-6);
    for (Index f = 0; f < nf; ++f)
    {
        if (!m.faceValid(f) || removed[f] || info[f].kind == Kind::Blocked)
            continue;
        bool narrow = true;
        m.forEachFaceCorner(f, [&](Index c) { narrow = narrow && m.edgeLength(m.cornerEdge(c)) <= widest; });
        patch[f] = narrow || info[f].forced;
    }
    // A patch is enclosed by strips and other patches; peel off faces touching anything else until none do.
    for (bool changed = true; changed;)
    {
        changed = false;
        for (Index f = 0; f < nf; ++f)
        {
            if (!patch[f] || info[f].forced)
                continue;
            bool enclosed = true;
            m.forEachFaceCorner(f, [&](Index c) {
                const Index g = across(m, m.cornerEdge(c), f);
                enclosed = enclosed && g != kInvalid && (removed[g] || patch[g]);
            });
            if (!enclosed)
            {
                patch[f] = 0;
                changed = true;
            }
        }
    }
    // Patches with no strip next to them are just small faces.
    std::vector<uint8_t> seen(nf, 0);
    std::vector<Index> group, stack;
    for (Index f = 0; f < nf; ++f)
    {
        if (!patch[f] || seen[f])
            continue;
        group.clear();
        stack = {f};
        seen[f] = 1;
        bool touchesStrip = false;
        while (!stack.empty())
        {
            const Index cur = stack.back();
            stack.pop_back();
            group.push_back(cur);
            touchesStrip = touchesStrip || info[cur].forced;
            m.forEachFaceCorner(cur, [&](Index c) {
                const Index g = across(m, m.cornerEdge(c), cur);
                if (g == kInvalid)
                    return;
                if (removed[g] && !patch[g])
                    touchesStrip = true;
                if (patch[g] && !seen[g])
                {
                    seen[g] = 1;
                    stack.push_back(g);
                }
            });
        }
        if (!touchesStrip)
            for (Index g : group)
                patch[g] = 0;
    }
}

/** The point nearest every plane of the main faces around the cluster, pulled weakly toward the cluster's centre. */
glm::dvec3 Debeveller::solve(const std::vector<Index>& points) const
{
    glm::dvec3 centre(0.0);
    for (Index p : points)
        centre += m.position(p);
    centre /= double(points.size());
    std::vector<std::pair<glm::dvec3, double>> planes;
    std::unordered_set<Index> faces;
    for (Index p : points)
        for (Index f : m.pointFaces(p))
        {
            if (removed[f] || !faces.insert(f).second)
                continue;
            const glm::dvec3 n = normal[f];
            const double d = glm::dot(n, m.faceCentroid(f));
            const bool known = std::any_of(planes.begin(), planes.end(), [&](const auto& q) {
                return glm::dot(q.first, n) > 1.0 - 1e-9 && std::abs(q.second - d) < 1e-7;
            });
            if (!known)
                planes.emplace_back(n, d);
        }
    if (planes.empty())
        return centre;
    const double pull = 1e-6;
    glm::dmat3 a(pull);
    glm::dvec3 b = centre * pull;
    for (const auto& [n, d] : planes)
    {
        a += glm::outerProduct(n, n);
        b += n * d;
    }
    if (std::abs(glm::determinant(a)) < 1e-18)
        return centre;
    const glm::dvec3 x = glm::inverse(a) * b;
    // Nearly parallel planes put the corner far off; such a fold is better left where the strip was.
    return glm::length(x - centre) > 8.0 * o.maxWidth ? centre : x;
}

Mesh Debeveller::run(DebevelResult& r)
{
    LILA_ZONE();

    classify();
    buildChains();
    removed.assign(m.faceCapacity(), 0);
    for (const Chain& ch : chains)
        if (ch.accepted)
            for (Index f : ch.faces)
                removed[f] = 1;
    findPatches();
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (patch[f])
            removed[f] = 1;

    for (const Chain& ch : chains)
    {
        if (ch.accepted)
            ++r.strips;
        else if (!ch.blocked && std::any_of(ch.faces.begin(), ch.faces.end(), [&](Index f) { return !patch[f]; }))
        {
            ++r.skipped;
            for (Index f : ch.faces)
                if (!patch[f])
                    r.skippedFaces.push_back(f);
        }
    }
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (removed[f])
            r.faces.push_back(f);
    std::sort(r.skippedFaces.begin(), r.skippedFaces.end());

    Mesh out = m;
    if (r.faces.empty())
        return out;

    UnionFind uf(m.pointCapacity());
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!removed[f])
            continue;
        if (patch[f])
        {
            const std::vector<Index> pts = m.facePoints(f);
            for (Index p : pts)
                uf.join(pts[0], p);
        }
        else
            for (Index e : info[f].rungs)
                uf.join(m.edgePoint(e, 0), m.edgePoint(e, 1));
    }
    std::unordered_map<Index, std::vector<Index>> clusters;
    for (Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p) && uf.find(p) != p)
            clusters[uf.find(p)].push_back(p);
    std::vector<Index> target(m.pointCapacity(), kInvalid);
    std::unordered_map<Index, glm::dvec3> corner;
    for (auto& [root, pts] : clusters)
    {
        pts.push_back(root);
        corner[root] = solve(pts);
        for (Index p : pts)
            if (p != root)
                target[p] = root;
    }
    auto at = [&](Index root) {
        auto it = corner.find(root);
        return it != corner.end() ? it->second : m.position(root);
    };

    // The rails bordering main faces become the restored edges; measure the bevel there before anything moves.
    std::vector<std::pair<Index, Index>> restored;
    std::vector<double> widths, segments;
    int straight = 0, round = 0;
    for (const Chain& ch : chains)
    {
        if (!ch.accepted)
            continue;
        segments.push_back(double(ch.faces.size()));
        auto mid = [&](Index e) { return (m.position(m.edgePoint(e, 0)) + m.position(m.edgePoint(e, 1))) * 0.5; };
        for (Index e : {ch.rails.front(), ch.rails.back()})
        {
            const Index a = uf.find(m.edgePoint(e, 0)), b = uf.find(m.edgePoint(e, 1));
            if (a == b)
                continue;
            restored.emplace_back(a, b);
            widths.push_back(pointLineDistance(mid(e), at(a), at(b)));
        }
        if (ch.faces.size() >= 2)
        {
            const glm::dvec3 a = mid(ch.rails.front()), b = mid(ch.rails.back());
            const double chord = glm::length(b - a);
            double sag = 0.0;
            for (size_t i = 1; i + 1 < ch.rails.size(); ++i)
                sag = std::max(sag, pointLineDistance(mid(ch.rails[i]), a, b));
            (chord > 0.0 && sag < 0.05 * chord ? straight : round)++;
        }
    }
    r.width = median(widths);
    r.segments = int(std::lround(median(segments)));
    r.profile = straight > round ? 0.25 : 0.5;

    std::vector<Index> looseEdges, loosePoints;
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (removed[f])
        {
            m.forEachFaceCorner(f, [&](Index c) {
                looseEdges.push_back(m.cornerEdge(c));
                loosePoints.push_back(m.cornerPoint(c));
            });
            out.removeFace(f);
        }
    for (const auto& [root, x] : corner)
        out.setPosition(root, x);
    weldPoints(out, target);
    std::erase_if(looseEdges, [&](Index e) { return !out.edgeValid(e); });
    std::erase_if(loosePoints, [&](Index p) { return !out.pointValid(p); });
    out.removeLoose(looseEdges, loosePoints);

    std::vector<Index> edges;
    for (const auto& [a, b] : restored)
        if (out.pointValid(a) && out.pointValid(b))
            if (const Index e = out.findEdge(a, b); e != kInvalid)
                edges.push_back(e);
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    if (o.hardEdges)
    {
        std::span<bool> hard = out.edgeAttrs().getOrAdd<bool>(attr::kHard);
        for (Index e : edges)
            hard[e] = true;
    }
    // Normals authored for the rounded corners would shade the sharp ones wrong.
    out.cornerAttrs().remove(attr::kNormal);
    out.cornerAttrs().remove(attr::kTangent);

    MeshRemap remap;
    out.compact(&remap);
    for (Index e : edges)
        if (e < remap.edges.size() && remap.edges[e] != kInvalid)
            r.edges.push_back(remap.edges[e]);
    std::sort(r.edges.begin(), r.edges.end());
    return out;
}
} // namespace

Mesh debevel(const Mesh& in, const DebevelOptions& opts, DebevelResult* result)
{
    LILA_ZONE();

    DebevelResult local;
    DebevelResult& r = result ? *result : local;
    r = {};
    return Debeveller(in, opts).run(r);
}

FaceRef faceRef(const Mesh& mesh, Index f)
{
    FaceRef r;
    if (!mesh.faceValid(f))
        return r;
    r.face = f;
    r.size = mesh.faceSize(f);
    r.centroid = mesh.faceCentroid(f);
    double shortest = std::numeric_limits<double>::max();
    mesh.forEachFaceCorner(f, [&](Index c) { shortest = std::min(shortest, mesh.edgeLength(mesh.cornerEdge(c))); });
    r.radius = 0.25 * shortest;
    return r;
}

namespace
{
uint64_t cellKey(int64_t x, int64_t y, int64_t z)
{
    return (uint64_t(x & 0x1fffff) << 42) | (uint64_t(y & 0x1fffff) << 21) | uint64_t(z & 0x1fffff);
}
} // namespace

FaceMatcher::FaceMatcher(const Mesh& mesh) : mMesh(mesh), mCentroids(mesh.faceCapacity())
{
    double area = 0.0;
    Index n = 0;
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
        if (mesh.faceValid(f))
        {
            mCentroids[f] = mesh.faceCentroid(f);
            area += mesh.faceArea(f);
            ++n;
        }
    mCell = n > 0 && area > 0.0 ? std::sqrt(area / double(n)) : 1.0;
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
        if (mesh.faceValid(f))
        {
            const glm::dvec3 c = glm::floor(mCentroids[f] / mCell);
            mGrid.emplace(cellKey(int64_t(c.x), int64_t(c.y), int64_t(c.z)), f);
        }
}

Index FaceMatcher::find(const FaceRef& ref, bool sameTopology) const
{
    if (ref.face == kInvalid && ref.size == 0)
        return kInvalid;
    if (sameTopology && mMesh.faceValid(ref.face) && mMesh.faceSize(ref.face) == ref.size)
        return ref.face;
    const glm::dvec3 c = glm::floor(ref.centroid / mCell);
    const int reach = std::max(1, int(std::ceil(ref.radius / mCell)));
    Index best = kInvalid;
    double bestDist = ref.radius;
    for (int dx = -reach; dx <= reach; ++dx)
        for (int dy = -reach; dy <= reach; ++dy)
            for (int dz = -reach; dz <= reach; ++dz)
            {
                auto [lo, hi] = mGrid.equal_range(cellKey(int64_t(c.x) + dx, int64_t(c.y) + dy, int64_t(c.z) + dz));
                for (auto it = lo; it != hi; ++it)
                {
                    const Index f = it->second;
                    if (mMesh.faceSize(f) != ref.size)
                        continue;
                    const double d = glm::length(mCentroids[f] - ref.centroid);
                    if (d <= bestDist)
                    {
                        bestDist = d;
                        best = f;
                    }
                }
            }
    return best;
}
} // namespace lila::geo
