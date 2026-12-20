#include "geo/Pieces.h"

#include "geo/CapUvs.h"

#include "core/Profile.h"
#include "geo/Normals.h"
#include "geo/Ops.h"
#include "geo/Topology.h"


#include <algorithm>
#include <array>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <tuple>
#include <set>

namespace lila::geo::pieces
{
namespace
{
constexpr std::string_view kSeamMark = "lila:pieceSeam";

/** A plane basis for projecting a cap: u and v perpendicular to n. */
void basis(const glm::dvec3& n, glm::dvec3& u, glm::dvec3& v)
{
    const glm::dvec3 a = std::abs(n.y) < 0.9 ? glm::dvec3(0, 1, 0) : glm::dvec3(1, 0, 0);
    u = glm::normalize(glm::cross(a, n));
    v = glm::cross(n, u);
}

/**
 * Open border edges whose two points both sit on the open border of another piece: halves modelled apart and never
 * welded, which meet without sharing edges. They count as seam for caps.
 */
std::vector<Index> touchingBorders(const Mesh& m)
{
    std::vector<Index> out;
    if (!m.faceAttrs().has(kLayer))
        return out;
    // The piece of each border point (or -2 when its faces belong to more than one).
    std::vector<int> pieceAt(m.pointCapacity(), -1);
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            m.forEachFaceCorner(f, [&](Index c) {
                int& p = pieceAt[m.cornerPoint(c)];
                const int id = pieceOf(m, f);
                p = p == -1 ? id : p == id ? p : -2;
            });
    constexpr double kTol = 1e-3;
    struct Key
    {
        int64_t x, y, z;
        bool operator<(const Key& o) const { return std::tie(x, y, z) < std::tie(o.x, o.y, o.z); }
    };
    auto keyOf = [](const glm::dvec3& v) { return Key{std::llround(v.x / kTol), std::llround(v.y / kTol), std::llround(v.z / kTol)}; };
    std::map<Key, std::vector<Index>> border;
    for (Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p) && m.isBoundaryPoint(p))
            border[keyOf(m.position(p))].push_back(p);
    auto meetsOther = [&](Index p) {
        const Key k = keyOf(m.position(p));
        for (int64_t dx = -1; dx <= 1; ++dx)
            for (int64_t dy = -1; dy <= 1; ++dy)
                for (int64_t dz = -1; dz <= 1; ++dz)
                    if (auto it = border.find({k.x + dx, k.y + dy, k.z + dz}); it != border.end())
                        for (Index q : it->second)
                            if (q != p && pieceAt[q] != pieceAt[p] && glm::length(m.position(q) - m.position(p)) <= kTol)
                                return true;
        return false;
    };
    for (Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e) && m.isBoundaryEdge(e) && meetsOther(m.edgePoint(e, 0)) && meetsOther(m.edgePoint(e, 1)))
            out.push_back(e);
    return out;
}

/** A cap face shades flat and is marked as cap. */
void finishCapFace(Mesh& m, Index f)
{
    const glm::dvec3 n = m.faceNormal(f);
    if (std::span<glm::vec3> nrm = m.cornerAttrs().get<glm::vec3>(attr::kNormal); nrm.size() == m.cornerCapacity())
        m.forEachFaceCorner(f, [&](Index c) { nrm[c] = glm::vec3(n); });
    glm::dvec3 u, v;
    basis(n, u, v);
    if (std::span<glm::vec4> tan = m.cornerAttrs().get<glm::vec4>(attr::kTangent); tan.size() == m.cornerCapacity())
        m.forEachFaceCorner(f, [&](Index c) { tan[c] = glm::vec4(glm::vec3(u), 1.0f); });
    m.faceAttrs().getOrAdd<bool>(kCapLayer)[f] = true;
}

struct InsetCap
{
    Index inner = kInvalid;
    std::vector<Index> ring;
};

/**
 * Replaces face f by a ring of quads and an inner face, its outline offset inward by inset. Each corner moves in along
 * its mitre; where the inset is wider than an edge (a bevelled corner), that edge's inner side shrinks to a point and its
 * ring face becomes a triangle, so nothing folds across itself. An inset that closes the whole face leaves f as it was.
 */
InsetCap insetCap(Mesh& m, Index f, double inset)
{
    InsetCap out;
    const glm::dvec3 n = m.faceNormal(f);
    const glm::dvec3 o = m.faceCentroid(f);
    glm::dvec3 u, v;
    basis(n, u, v);
    const std::vector<Index> outer = m.facePoints(f);
    const size_t k = outer.size();
    std::vector<glm::dvec2> q(k);
    for (size_t i = 0; i < k; ++i)
        q[i] = {glm::dot(m.position(outer[i]) - o, u), glm::dot(m.position(outer[i]) - o, v)};
    // Inward is to the left of each edge for a counter-clockwise outline (the face's own winding seen from n).
    auto inward = [](glm::dvec2 e) {
        const double len = glm::length(e);
        return len > 1e-12 ? glm::dvec2(-e.y, e.x) / len : glm::dvec2(0.0);
    };
    auto edgeOf = [&](size_t e) { return q[(e + 1) % k] - q[e]; };
    std::vector<size_t> active;
    for (size_t e = 0; e < k; ++e)
        if (glm::length(edgeOf(e)) > 1e-9)
            active.push_back(e);
    // Where the offset lines of two edges meet; lines in one direction meet at the corner between them, moved in.
    auto meet = [&](size_t a, size_t b) {
        const glm::dvec2 da = glm::normalize(edgeOf(a)), db = glm::normalize(edgeOf(b));
        const glm::dvec2 pa = q[a] + inward(da) * inset, pb = q[b] + inward(db) * inset;
        const double det = da.x * db.y - da.y * db.x;
        if (std::abs(det) < 1e-6)
            return (q[(a + 1) % k] + inward(da) * inset + pb) * 0.5;
        const glm::dvec2 w = pb - pa;
        return pa + da * ((w.x * db.y - w.y * db.x) / det);
    };
    // An edge whose inner side turns round is narrower than the inset: it drops out and its neighbours meet instead, so a
    // rounded corner closes to the sharp corner its two sides make. The shortest goes first.
    while (active.size() >= 3)
    {
        const size_t n2 = active.size();
        size_t drop = n2;
        double worst = 1e-9;
        for (size_t i = 0; i < n2; ++i)
        {
            const glm::dvec2 a = meet(active[(i + n2 - 1) % n2], active[i]), b = meet(active[i], active[(i + 1) % n2]);
            const double along = glm::dot(b - a, glm::normalize(edgeOf(active[i])));
            if (along < worst)
            {
                worst = along;
                drop = i;
            }
        }
        if (drop == n2)
            break;
        active.erase(active.begin() + std::ptrdiff_t(drop));
    }
    if (active.size() < 3)
    {
        out.ring = {f};
        return out;
    }
    // Each outline point goes to the inner corner between the kept edges either side of it.
    std::vector<size_t> group(k);
    std::vector<glm::dvec2> in(k);
    for (size_t i = 0; i < k; ++i)
    {
        size_t next = 0;
        while (next < active.size() && active[next] < i)
            ++next;
        next %= active.size();
        const size_t before = (next + active.size() - 1) % active.size();
        group[i] = next;
        in[i] = meet(active[before], active[next]);
    }
    std::vector<size_t> distinct;
    for (size_t i = 0; i < k; ++i)
        if (std::find(distinct.begin(), distinct.end(), group[i]) == distinct.end())
            distinct.push_back(group[i]);
    if (distinct.size() < 3)
    {
        out.ring = {f};
        return out;
    }
    std::map<size_t, Index> pointOf;
    for (size_t i = 0; i < k; ++i)
        if (!pointOf.count(group[i]))
            pointOf[group[i]] = m.addPoint(o + u * in[i].x + v * in[i].y);
    m.removeFace(f);
    for (size_t i = 0; i < k; ++i)
    {
        const size_t j = (i + 1) % k;
        const Index a = pointOf[group[i]], b = pointOf[group[j]];
        const Index face = a == b ? m.addFace(std::array<Index, 3>{outer[i], outer[j], a}, f, {})
                                  : m.addFace(std::array<Index, 4>{outer[i], outer[j], b, a}, f, {});
        if (face != kInvalid)
            out.ring.push_back(face);
    }
    std::vector<Index> inner;
    for (size_t i = 0; i < k; ++i)
        if (inner.empty() || (inner.back() != pointOf[group[i]] && inner.front() != pointOf[group[i]]))
            inner.push_back(pointOf[group[i]]);
    out.inner = m.addFace(inner, f, {});
    return out;
}

/**
 * Replaces a four-cornered many-sided face by a plain grid carrying its border points straight across, the way the edge
 * lines of a box run over its top. Returns the new faces, or f alone where the outline is no such patch (not four
 * corners, or opposite sides with different point counts).
 */
std::vector<Index> gridCap(Mesh& m, Index f)
{
    const std::vector<Index> ring = m.facePoints(f);
    const size_t k = ring.size();
    if (k <= 4)
        return {f};
    std::vector<size_t> corners;
    for (size_t i = 0; i < k; ++i)
    {
        const glm::dvec3 a = m.position(ring[i]) - m.position(ring[(i + k - 1) % k]), b = m.position(ring[(i + 1) % k]) - m.position(ring[i]);
        const double la = glm::length(a), lb = glm::length(b);
        if (la > 1e-9 && lb > 1e-9 && glm::dot(a, b) / (la * lb) < std::cos(glm::radians(30.0)))
            corners.push_back(i);
    }
    if (corners.size() != 4)
        return {f};
    const size_t na = corners[1] - corners[0], nb = corners[2] - corners[1];
    if (corners[3] - corners[2] != na || k - corners[3] + corners[0] != nb)
        return {f};
    auto at = [&](size_t i) { return ring[(corners[0] + i) % k]; };
    std::vector<Index> grid((na + 1) * (nb + 1), kInvalid);
    auto cell = [&](size_t i, size_t j) -> Index& { return grid[j * (na + 1) + i]; };
    for (size_t i = 0; i <= na; ++i)
    {
        cell(i, 0) = at(i);
        cell(na - i, nb) = at(na + nb + i);
    }
    for (size_t j = 0; j <= nb; ++j)
    {
        cell(na, j) = at(na + j);
        cell(0, nb - j) = at(2 * na + nb + j);
    }
    for (size_t j = 1; j < nb; ++j)
        for (size_t i = 1; i < na; ++i)
        {
            const double u = double(i) / double(na), v = double(j) / double(nb);
            auto p = [&](size_t x, size_t y) { return m.position(cell(x, y)); };
            const glm::dvec3 sides = p(i, 0) * (1.0 - v) + p(i, nb) * v + p(0, j) * (1.0 - u) + p(na, j) * u;
            const glm::dvec3 ends = p(0, 0) * ((1.0 - u) * (1.0 - v)) + p(na, 0) * (u * (1.0 - v)) + p(0, nb) * ((1.0 - u) * v) + p(na, nb) * (u * v);
            cell(i, j) = m.addPoint(sides - ends);
        }
    m.removeFace(f);
    std::vector<Index> out;
    for (size_t j = 0; j < nb; ++j)
        for (size_t i = 0; i < na; ++i)
            if (const Index g = m.addFace(std::array<Index, 4>{cell(i, j), cell(i + 1, j), cell(i + 1, j + 1), cell(i, j + 1)}, f, {}); g != kInvalid)
                out.push_back(g);
    return out;
}

/** Closes each loop of seam-marked border edges with one face, wound against the faces beside it. Returns the caps made. */
std::vector<CapFaces> addCaps(Mesh& m, const CapProfile& profile, std::span<const CapJoint> joints)
{
    std::span<const bool> marked = std::as_const(m).edgeAttrs().get<bool>(kSeamMark);
    if (marked.empty())
        return {};
    const std::vector<bool> mark(marked.begin(), marked.end());
    std::vector<EdgePath> loops = boundaryLoops(m);
    std::vector<CapFaces> caps;
    for (EdgePath& loop : loops)
    {
        if (!loop.closed || loop.points.size() < 3)
            continue;
        bool seam = true;
        for (Index e : loop.edges)
            seam = seam && e < mark.size() && mark[e];
        if (!seam)
            continue;
        const Index c0 = m.edgeCorner(loop.edges.front());
        const Index side = m.cornerFace(c0);
        // The cap runs each border edge the other way from the face beside it.
        const Index a = m.cornerPoint(c0), b = m.cornerNextPoint(c0);
        std::vector<Index> pts = loop.points;
        const size_t ia = size_t(std::find(pts.begin(), pts.end(), a) - pts.begin());
        if (pts[(ia + 1) % pts.size()] == b)
            std::reverse(pts.begin(), pts.end());
        std::vector<Index> sideFaces;
        for (Index e : loop.edges)
            if (Index c = m.edgeCorner(e); c != kInvalid)
                sideFaces.push_back(m.cornerFace(c));
        std::optional<JointFaces> stepped;
        for (const CapJoint& j : joints)
            if (!stepped)
                stepped = closeJoint(m, pts, j, side);
        if (stepped)
        {
            std::vector<Index> top;
            for (Index t : stepped->top)
                for (Index g : gridCap(m, t))
                    top.push_back(g);
            CapFaces cap{top.empty() ? stepped->sides : top, stepped->sides, std::move(sideFaces)};
            cap.all.insert(cap.all.end(), top.begin(), top.end());
            for (Index g : cap.all)
            {
                finishCapFace(m, g);
                m.faceAttrs().getOrAdd<bool>(kJointLayer)[g] = true;
            }
            keepRimsSharp(m);
            caps.push_back(std::move(cap));
            continue;
        }
        const Index f = m.addFace(pts, side, {});
        if (f == kInvalid)
            continue;
        finishCapFace(m, f);
        {
            // The rim stays a sharp corner whatever runs on the capped piece afterwards.
            std::span<bool> hard = m.edgeAttrs().getOrAdd<bool>(attr::kHard);
            for (Index e : loop.edges)
                hard[e] = true;
            std::span<float> crease = m.edgeAttrs().getOrAdd<float>(attr::kCrease);
            for (Index e : loop.edges)
                crease[e] = kRimCrease;
            std::span<bool> keep = m.edgeAttrs().getOrAdd<bool>(kKeepSharpLayer);
            for (Index e : loop.edges)
                keep[e] = true;
        }
        // A flat ring first, then a straight rise: the raised panel of a pillar's top. The inset clamps where the border
        // has short edges (bevelled corners), so it never folds across itself.
        std::vector<Index> top{f}, made;
        if (profile.inset > 0.0)
        {
            const InsetCap r = insetCap(m, f, profile.inset);
            top = r.inner == kInvalid ? std::vector<Index>{} : std::vector<Index>{r.inner};
            made.insert(made.end(), r.ring.begin(), r.ring.end());
        }
        if (profile.height != 0.0 && !top.empty())
        {
            ExtrudeOptions eo;
            eo.offset = profile.height;
            eo.keepBack = false;
            const ExtrudeResult r = extrudeFaces(m, top, eo);
            top = r.faces;
            made.insert(made.end(), r.sides.begin(), r.sides.end());
        }
        // The outline's own edge lines run straight across the top, with no extra rings for a bevel to run into.
        std::vector<Index> filled;
        for (Index t : top)
            for (Index g : gridCap(m, t))
                filled.push_back(g);
        for (Index g : made)
        {
            finishCapFace(m, g);
            std::span<bool> hard = m.edgeAttrs().getOrAdd<bool>(attr::kHard);
            m.forEachFaceCorner(g, [&](Index c) { hard[m.cornerEdge(c)] = true; });
        }
        for (Index g : filled)
            if (m.faceValid(g))
                finishCapFace(m, g);
        CapFaces cap{filled.empty() ? made : filled, made, std::move(sideFaces)};
        cap.all.insert(cap.all.end(), filled.begin(), filled.end());
        caps.push_back(std::move(cap));
    }
    return caps;
}
} // namespace

Index insetFace(Mesh& mesh, Index f, double inset) { return insetCap(mesh, f, inset).inner; }

void keepRimsSharp(Mesh& mesh)
{
    const std::span<const bool> layer = std::as_const(mesh).faceAttrs().get<bool>(kCapLayer);
    if (layer.empty())
        return;
    const std::vector<bool> cap(layer.begin(), layer.end());
    const std::span<const bool> jointLayer = std::as_const(mesh).faceAttrs().get<bool>(kJointLayer);
    const std::vector<bool> joint(jointLayer.begin(), jointLayer.end());
    auto inJoint = [&](Index f) { return f < joint.size() && joint[f]; };
    std::span<bool> hard = mesh.edgeAttrs().getOrAdd<bool>(attr::kHard);
    std::span<bool> keep = mesh.edgeAttrs().getOrAdd<bool>(kKeepSharpLayer);
    std::span<float> crease = mesh.edgeAttrs().getOrAdd<float>(attr::kCrease);
    for (Index e = 0; e < mesh.edgeCapacity(); ++e)
    {
        if (!mesh.edgeValid(e) || !mesh.isManifoldEdge(e))
            continue;
        const Index c = mesh.edgeCorner(e);
        const Index a = mesh.cornerFace(c), b = mesh.cornerFace(mesh.cornerRadial(c));
        const bool fold = inJoint(a) && inJoint(b) && glm::dot(mesh.faceNormal(a), mesh.faceNormal(b)) < std::cos(glm::radians(30.0));
        if (cap[a] == cap[b] && !fold)
            continue;
        hard[e] = keep[e] = true;
        crease[e] = kRimCrease;
    }
}

int pieceOf(const Mesh& mesh, Index face)
{
    std::span<const int32_t> ids = mesh.faceAttrs().get<int32_t>(kLayer);
    return face < ids.size() ? int(ids[face]) : 0;
}

std::vector<int> used(const Mesh& mesh)
{
    std::set<int> ids;
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
        if (mesh.faceValid(f))
            ids.insert(pieceOf(mesh, f));
    return {ids.begin(), ids.end()};
}

std::vector<size_t> faceCounts(const Mesh& mesh)
{
    std::vector<size_t> out;
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
        if (mesh.faceValid(f))
        {
            const int p = std::max(0, pieceOf(mesh, f));
            if (size_t(p) >= out.size())
                out.resize(size_t(p) + 1, 0);
            ++out[size_t(p)];
        }
    return out;
}

void assign(Mesh& mesh, std::span<const Index> faces, int piece)
{
    std::span<int32_t> ids = mesh.faceAttrs().getOrAdd<int32_t>(kLayer);
    for (Index f : faces)
        if (f < ids.size())
            ids[f] = piece;
}

std::vector<Index> seamEdges(const Mesh& mesh)
{
    std::vector<Index> out;
    if (!mesh.faceAttrs().has(kLayer))
        return out;
    for (Index e = 0; e < mesh.edgeCapacity(); ++e)
    {
        if (!mesh.edgeValid(e))
            continue;
        int first = -1;
        bool differ = false;
        mesh.forEachEdgeCorner(e, [&](Index c) {
            const int p = pieceOf(mesh, mesh.cornerFace(c));
            if (first < 0)
                first = p;
            else if (p != first)
                differ = true;
        });
        if (differ)
            out.push_back(e);
    }
    return out;
}

std::vector<Piece> split(const Mesh& mesh, const SplitOptions& opts)
{
    LILA_ZONE();

    Mesh whole = mesh;
    if (opts.bakeNormals && std::as_const(whole).cornerAttrs().get<glm::vec3>(attr::kNormal).size() != whole.cornerCapacity())
        updateCornerNormals(whole);
    if (opts.tangents)
        updateTangents(whole);
    {
        std::span<bool> mark = whole.edgeAttrs().getOrAdd<bool>(kSeamMark);
        for (Index e : seamEdges(whole))
            mark[e] = true;
        for (Index e : touchingBorders(whole))
            mark[e] = true;
    }

    std::vector<Piece> out;
    std::vector<std::vector<CapFaces>> caps;
    for (int id : used(whole))
    {
        Piece p;
        p.id = id;
        p.mesh = whole;
        std::vector<Index> drop;
        for (Index f = 0; f < p.mesh.faceCapacity(); ++f)
            if (p.mesh.faceValid(f) && pieceOf(p.mesh, f) != id)
                drop.push_back(f);
        for (Index f : drop)
            p.mesh.removeFace(f);
        p.mesh.removeAllLoose();
        MeshRemap remap;
        p.mesh.compact(&remap);
        p.source.assign(p.mesh.pointCapacity(), kInvalid);
        for (Index old = 0; old < remap.points.size(); ++old)
            if (remap.points[old] != kInvalid)
                p.source[remap.points[old]] = old;
        caps.emplace_back();
        if (opts.capped && opts.capped(id))
            caps.back() = addCaps(p.mesh, opts.profile ? opts.profile(id) : CapProfile{}, opts.joints);
        for (const CapFaces& c : caps.back())
            p.capFaces += Index(c.all.size());
        p.mesh.edgeAttrs().remove(kSeamMark);
        out.push_back(std::move(p));
    }
    std::vector<PlacedCap> placed;
    for (size_t i = 0; i < out.size(); ++i)
        for (const CapFaces& c : caps[i])
            placed.push_back({&out[i].mesh, &c});
    layOutCaps(whole, placed);
    return out;
}

Mesh splitJoined(const Mesh& mesh, const SplitOptions& opts, const std::function<bool(int piece)>& hidden)
{
    Mesh out;
    bool first = true;
    for (Piece& p : split(mesh, opts))
    {
        if (hidden && hidden(p.id))
            continue;
        if (first)
            out = std::move(p.mesh);
        else
            out.append(p.mesh);
        first = false;
    }
    if (first)
    {
        out = mesh;
        out.clear();
    }
    return out;
}

size_t assignByPlane(Mesh& mesh, const glm::dvec3& origin, const glm::dvec3& normal, int above, int below, bool cut, double tolerance,
                     const std::function<bool(const glm::dvec3&)>& within)
{
    const glm::dvec3 n = glm::normalize(normal);
    if (cut)
        cutAlongPlane(mesh, origin, n, tolerance, within);
    std::span<int32_t> ids = mesh.faceAttrs().getOrAdd<int32_t>(kLayer);
    size_t crossing = 0;
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
    {
        if (!mesh.faceValid(f))
            continue;
        double lo = 0.0, hi = 0.0;
        mesh.forEachFaceCorner(f, [&](Index c) {
            const double d = glm::dot(mesh.position(mesh.cornerPoint(c)) - origin, n);
            lo = std::min(lo, d);
            hi = std::max(hi, d);
        });
        const glm::dvec3 centre = mesh.faceCentroid(f);
        if (within && !within(centre - glm::dot(centre - origin, n) * n))
            continue;
        if (lo < -tolerance && hi > tolerance)
            ++crossing;
        if (glm::dot(centre - origin, n) > 0.0)
            ids[f] = above;
        else if (ids[f] == above)
            ids[f] = below;
    }
    return crossing;
}

Mesh applyToFaces(const Mesh& mesh, const std::vector<char>& inside, const std::function<Mesh(const Mesh&)>& fn)
{
    LILA_ZONE();

    auto keepOnly = [&](bool in) {
        Mesh m = mesh;
        for (Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f) && (f < inside.size() && inside[f]) != in)
                m.removeFace(f);
        m.removeAllLoose();
        m.compact();
        return m;
    };
    Mesh part = keepOnly(true);
    if (part.numFaces() == 0)
        return mesh;
    Mesh out = keepOnly(false);
    Mesh done = fn(part);
    // The rest's border points, where the part was cut out, by position.
    std::map<std::tuple<int64_t, int64_t, int64_t>, Index> rim;
    constexpr double kTol = 1e-5;
    auto key = [](const glm::dvec3& v) { return std::tuple{std::llround(v.x / kTol), std::llround(v.y / kTol), std::llround(v.z / kTol)}; };
    for (Index p = 0; p < out.pointCapacity(); ++p)
        if (out.pointValid(p) && out.isBoundaryPoint(p))
            rim.emplace(key(out.position(p)), p);
    const Index offset = out.append(done);
    std::vector<std::pair<Index, Index>> weld;
    for (Index q = offset; q < out.pointCapacity(); ++q)
        if (out.pointValid(q) && out.isBoundaryPoint(q))
            if (auto it = rim.find(key(out.position(q))); it != rim.end())
                weld.push_back({q, it->second});
    for (const auto& [q, to] : weld)
        for (Index f : out.pointFaces(q))
        {
            std::vector<Index> pts = out.facePoints(f);
            for (Index& v : pts)
                if (v == q)
                    v = to;
            out.setFacePoints(f, pts);
        }
    out.removeAllLoose();
    out.compact();
    return out;
}

void attach(Mesh& into, const Mesh& part, int piece)
{
    LILA_ZONE();

    // The piece's open border loops in into, and the part's, matched loop to loop: same point count, nearest centres.
    auto ofPiece = [&](const EdgePath& loop) {
        const Index c = into.edgeCorner(loop.edges.front());
        return c != kInvalid && pieceOf(into, into.cornerFace(c)) == piece;
    };
    std::vector<EdgePath> rims;
    for (EdgePath& l : boundaryLoops(into))
        if (l.closed && !l.edges.empty() && ofPiece(l))
            rims.push_back(std::move(l));
    const bool normals = into.cornerAttrs().has(attr::kNormal) && !part.cornerAttrs().has(attr::kNormal);
    const Index firstFace = into.faceCapacity();
    const Index offset = into.append(part);
    std::vector<EdgePath> caps;
    for (EdgePath& l : boundaryLoops(into))
        if (l.closed && !l.points.empty() && l.points.front() >= offset)
            caps.push_back(std::move(l));
    auto centre = [&](const EdgePath& l) {
        glm::dvec3 sum(0.0);
        for (Index p : l.points)
            sum += into.position(p);
        return sum / double(l.points.size());
    };
    std::vector<std::pair<Index, Index>> weld;
    std::vector<char> used(rims.size(), 0);
    for (const EdgePath& cap : caps)
    {
        int best = -1;
        double bestD = std::numeric_limits<double>::max();
        for (size_t r = 0; r < rims.size(); ++r)
            if (!used[r] && rims[r].points.size() == cap.points.size())
                if (const double d = glm::length(centre(rims[r]) - centre(cap)); d < bestD)
                {
                    bestD = d;
                    best = int(r);
                }
        if (best < 0)
            continue;
        used[size_t(best)] = 1;
        const std::vector<Index>& rim = rims[size_t(best)].points;
        const size_t n = rim.size();
        // The rotation and direction that put each cap point on its rim point, closest overall.
        double bestSum = std::numeric_limits<double>::max();
        size_t shift = 0;
        bool reversed = false;
        for (int dir = 0; dir < 2; ++dir)
            for (size_t k = 0; k < n; ++k)
            {
                double sum = 0.0;
                for (size_t i = 0; i < n && sum < bestSum; ++i)
                    sum += glm::length(into.position(cap.points[i]) - into.position(rim[dir ? (k + n - i) % n : (k + i) % n]));
                if (sum < bestSum)
                {
                    bestSum = sum;
                    shift = k;
                    reversed = dir == 1;
                }
            }
        for (size_t i = 0; i < n; ++i)
            weld.push_back({cap.points[i], rim[reversed ? (shift + n - i) % n : (shift + i) % n]});
    }
    for (const auto& [q, to] : weld)
        for (Index f : into.pointFaces(q))
        {
            std::vector<Index> pts = into.facePoints(f);
            for (Index& v : pts)
                if (v == q)
                    v = to;
            into.setFacePoints(f, pts);
        }
    std::span<bool> hard = into.edgeAttrs().getOrAdd<bool>(attr::kHard);
    std::span<float> crease = into.edgeAttrs().getOrAdd<float>(attr::kCrease);
    for (Index e = 0; e < into.edgeCapacity(); ++e)
        if (into.edgeValid(e) && into.isManifoldEdge(e))
        {
            const Index c = into.edgeCorner(e);
            if ((into.cornerFace(c) < firstFace) != (into.cornerFace(into.cornerRadial(c)) < firstFace))
            {
                hard[e] = true;
                crease[e] = kRimCrease;
            }
        }
    // Only now: beside the rim the faces can be so small that taking its points turns them a long way.
    if (normals)
    {
        const std::vector<glm::vec3> n = cornerNormals(into);
        std::span<glm::vec3> dst = into.cornerAttrs().get<glm::vec3>(attr::kNormal);
        for (Index f = firstFace; f < into.faceCapacity(); ++f)
            if (into.faceValid(f))
                into.forEachFaceCorner(f, [&](Index c) { dst[c] = n[c]; });
    }
    into.removeAllLoose();
    into.compact();
}

std::vector<float> scopeWeights(const Mesh& mesh, int piece, bool lockSeam, int rings)
{
    const Index n = mesh.pointCapacity();
    std::vector<uint8_t> in(n, 0), other(n, 0);
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
    {
        if (!mesh.faceValid(f))
            continue;
        const bool mine = pieceOf(mesh, f) == piece;
        mesh.forEachFaceCorner(f, [&](Index c) { (mine ? in : other)[mesh.cornerPoint(c)] = 1; });
    }
    std::vector<float> w(n, 0.0f);
    std::vector<int> ring(n, -1);
    std::deque<Index> queue;
    for (Index p = 0; p < n; ++p)
    {
        if (!in[p])
            continue;
        if (!other[p])
            w[p] = 1.0f;
        else if (lockSeam)
        {
            ring[p] = 0;
            queue.push_back(p);
        }
        else
            w[p] = 1.0f;
    }
    if (!lockSeam || rings <= 0)
        return w;
    while (!queue.empty())
    {
        const Index p = queue.front();
        queue.pop_front();
        if (ring[p] >= rings)
            continue;
        mesh.forEachPointEdge(p, [&](Index e) {
            const Index q = mesh.edgeOtherPoint(e, p);
            if (in[q] && !other[q] && ring[q] < 0)
            {
                ring[q] = ring[p] + 1;
                queue.push_back(q);
            }
        });
    }
    for (Index p = 0; p < n; ++p)
        if (ring[p] > 0)
        {
            const float t = float(ring[p]) / float(rings + 1);
            w[p] = t * t * (3.0f - 2.0f * t);
        }
    return w;
}
} // namespace lila::geo::pieces
