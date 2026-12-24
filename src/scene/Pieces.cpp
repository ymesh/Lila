#include "scene/Pieces.h"

#include "core/Log.h"
#include "core/MainQueue.h"
#include "core/Profile.h"
#include "geo/Mesh.h"
#include "geo/Normals.h"
#include "geo/Ops.h"
#include "geo/Pieces.h"
#include "geo/Topology.h"
#include "math/MathCore.h"
#include "ops/Command.h"
#include "ops/CommandOptions.h"
#include "ops/Undo.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/Instancing.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/Morphs.h"
#include "scene/RigUtil.h"
#include "scene/SceneIndex.h"
#include "scene/Skin.h"
#include "scene/SplitMesh.h"
#include "scene/Transform.h"

#include <algorithm>
#include <format>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>

namespace lila::scene
{
// Named, not anonymous: unity builds share this file's anonymous namespace with the other modifiers'.
namespace piecesImpl
{
using geo::Index;
using geo::kInvalid;
using pieces::PieceInfo;
using pieces::PieceTable;

enum Attr
{
    kInMesh,
    kEnabled,
    kExportEnabled,
    kPieces,
    kLayout,
    kOutMesh,
    kPlaneMatrix,
    kMeshMatrix,
    kPlaneAbove,
    kPlaneWidth,
    kPlaneLength,
    kPlaneUnbound,
    kCapSource,
    kCapKey,
};

/** splitPlane's own attrs, after the locator's. */
enum PlaneAttr
{
    kWidth = Locator::kDrawSize + 1,
    kLength,
    kUnbound,
};

const std::vector<std::string> kLayoutNames = {"separateMeshes", "sections"};

std::shared_ptr<const PieceTable> tableOf(const Node& n) { return std::dynamic_pointer_cast<const PieceTable>(n.as<DataPtr>(kPieces)); }

/** The connected split plane in the mesh's object space, if one is connected. */
std::optional<pieces::PlaneSplit> planeOf(const Node& n)
{
    const Graph* g = n.graph();
    if (!g || !g->source({n.id(), kPlaneMatrix, -1}))
        return std::nullopt;
    const glm::dmat4 plane = n.as<glm::dmat4>(kPlaneMatrix);
    const glm::dmat4 mesh = n.as<glm::dmat4>(kMeshMatrix);
    // The plane's normal is its +Y: a normal transforms by the inverse transpose of the matrix taking plane space to mesh space.
    const glm::dmat4 planeToMesh = glm::inverse(mesh) * plane;
    const glm::dvec3 up = glm::transpose(glm::inverse(glm::dmat3(planeToMesh))) * glm::dvec3(0.0, 1.0, 0.0);
    if (glm::length(up) < 1e-12)
        return std::nullopt;
    pieces::PlaneSplit out;
    out.origin = glm::dvec3(planeToMesh[3]);
    out.normal = glm::normalize(up);
    out.above = int(n.as<int64_t>(kPlaneAbove));
    out.toPlane = glm::inverse(planeToMesh);
    out.width = n.as<double>(kPlaneWidth);
    out.length = n.as<double>(kPlaneLength);
    out.unbound = n.as<bool>(kPlaneUnbound);
    return out;
}

/** The modifiers under a Pieces modifier, first applied first, and the base mesh they start from. */
struct StackBelow
{
    std::vector<const ModifierNode*> mods;
    MeshPtr base;
};

/** Null when the stack can't be run again from here: a modifier without an apply, or no base. */
std::optional<StackBelow> stackBelow(const Node& n)
{
    const Graph* g = n.graph();
    if (!g)
        return std::nullopt;
    StackBelow out;
    PlugRef plug{n.id(), kInMesh, -1};
    while (const auto src = g->source(plug))
    {
        const Node* s = g->node(src->node);
        if (!s)
            return std::nullopt;
        if (const ModifierNode* m = modifiers::asModifier(s))
        {
            if (!m->apply)
                return std::nullopt;
            out.mods.push_back(m);
            plug = {m->id(), m->inAttr, -1};
            continue;
        }
        out.base = s->as<MeshPtr>(src->attr);
        break;
    }
    if (!out.base)
        return std::nullopt;
    std::reverse(out.mods.begin(), out.mods.end());
    return out;
}

/** What caps are made from, the split plane aside: the base's shape, and which pieces are capped and how. */
std::string capKeyOf(const Node& n, const geo::Mesh& base)
{
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](const void* data, size_t bytes) {
        for (size_t i = 0; i < bytes; ++i)
            h = (h ^ static_cast<const unsigned char*>(data)[i]) * 1099511628211ull;
    };
    mix(base.positions().data(), base.positions().size_bytes());
    if (std::span<const int32_t> ids = base.faceAttrs().get<int32_t>(geo::pieces::kLayer); !ids.empty())
        mix(ids.data(), ids.size_bytes());
    if (const std::shared_ptr<const PieceTable> t = tableOf(n))
        for (const PieceInfo& p : t->pieces)
        {
            const double v[4] = {p.cap ? 1.0 : 0.0, p.capInset, p.capHeight, p.capLongSides ? 1.0 : 0.0};
            mix(v, sizeof(v));
        }
    return std::format("{}:{}:{:016x}", base.numPoints(), base.numFaces(), h);
}

/** Where the split plane cuts, in mesh space: its side and offset, and its rectangle's frame when it is bounded. */
std::vector<double> capPlaneOf(const Node& n)
{
    const auto pl = planeOf(n);
    if (!pl)
        return {};
    std::vector<double> v{double(pl->above), pl->normal.x, pl->normal.y, pl->normal.z, glm::dot(pl->origin, pl->normal)};
    if (!pl->unbound)
    {
        v.insert(v.end(), {pl->width, pl->length});
        for (int c = 0; c < 4; ++c)
            v.insert(v.end(), {pl->toPlane[c].x, pl->toPlane[c].z});
    }
    return v;
}

/** The stored capped pieces while they still belong to this base, these settings and this cut, else null. */
MeshPtr storedCaps(const Node& n, const geo::Mesh& base)
{
    const MeshPtr m = n.as<MeshPtr>(kCapSource);
    const json key = m ? json::parse(n.as<std::string>(kCapKey), nullptr, false) : json();
    if (!key.is_object() || key.value("base", "") != capKeyOf(n, base))
        return nullptr;
    // Within rounding: a mesh moved along with its plane is still cut in the same place.
    const std::vector<double> was = key.value("plane", std::vector<double>{}), now = capPlaneOf(n);
    const bool same = std::ranges::equal(was, now, [](double a, double b) { return std::abs(a - b) <= 1e-5 * std::max(1.0, std::abs(a)); });
    return same ? m : nullptr;
}

/** A mesh with its pieces marked: cut by the split plane, and its seams stepped where a cap asks for it. */
struct Parted
{
    geo::Mesh mesh;
    geo::pieces::JointCuts joints;
};

Parted parted(const Node& n, const geo::Mesh& base)
{
    Parted out{base, {}};
    const auto pl = planeOf(n);
    std::vector<geo::pieces::JointWish> wishes;
    if (const std::shared_ptr<const PieceTable> t = tableOf(n))
        for (size_t i = 0; i < t->pieces.size(); ++i)
            if (const PieceInfo& p = t->pieces[i]; p.cap && p.capLongSides && p.capInset > 0.0 && p.capHeight != 0.0)
                wishes.push_back({int(i), p.capInset, p.capHeight});
    // A modifier applied under a joint baked its lines in, where the modifiers after it may have moved them: cutting them
    // again would lay a second set beside them.
    if (!wishes.empty() && base.faceAttrs().has(geo::pieces::kLayer))
        if (std::vector<geo::pieces::CapJoint> js = geo::pieces::steppedJoints(base, wishes);
            !js.empty() && (!pl || std::ranges::all_of(js, [&](const geo::pieces::CapJoint& j) {
                return std::abs(glm::dot(j.origin - pl->origin, pl->normal)) < 2e-3 && std::abs(glm::dot(j.normal, pl->normal)) > 1.0 - 1e-6;
            })))
        {
            out.joints.joints = std::move(js);
            return out;
        }
    if (pl)
        geo::pieces::assignByPlane(out.mesh, pl->origin, pl->normal, pl->above, 0, true, 1e-3,
                                   pl->unbound ? std::function<bool(const glm::dvec3&)>{} : [&](const glm::dvec3& p) { return pl->contains(p); });
    if (out.mesh.faceAttrs().has(geo::pieces::kLayer))
        out.joints = geo::pieces::cutJoints(out.mesh, wishes);
    return out;
}

/** Every capped piece with its cap on, joined as one mesh of separate parts, before the modifiers under Pieces run. */
geo::Mesh cappedPieces(const Node& n, const geo::Mesh& base)
{
    if (const MeshPtr stored = storedCaps(n, base))
        return *stored;
    const std::shared_ptr<const PieceTable> t = tableOf(n);
    auto info = [&](int id) -> const PieceInfo* { return t && id >= 0 && size_t(id) < t->pieces.size() ? &t->pieces[size_t(id)] : nullptr; };
    Parted p0 = parted(n, base);
    const geo::Mesh& cut = p0.mesh;
    geo::Mesh out;
    if (!cut.faceAttrs().has(geo::pieces::kLayer))
        return out;
    geo::pieces::SplitOptions o;
    o.capped = [&](int id) { const PieceInfo* p = info(id); return p && p->cap; };
    o.profile = [&](int id) {
        const PieceInfo* p = info(id);
        return p ? geo::pieces::CapProfile{p->capInset, p->capHeight} : geo::pieces::CapProfile{};
    };
    o.bakeNormals = false;
    o.joints = std::move(p0.joints.joints);
    for (geo::pieces::Piece& p : geo::pieces::split(cut, o))
        if (p.capFaces > 0)
        {
            if (out.empty())
                out = std::move(p.mesh);
            else
                out.append(p.mesh);
        }
    return out;
}

/**
 * Capped pieces, or a whole mesh with its joints cut in, through the modifiers as the viewport runs them, their rims and
 * joint lines held in place throughout.
 */
geo::Mesh runStack(geo::Mesh m, std::span<const ModifierNode* const> mods, std::span<const geo::pieces::CapJoint> joints = {})
{
    geo::pieces::holdJoints(m, joints, true);
    for (const ModifierNode* mod : mods)
        if (mod->as<bool>(mod->enabledAttr))
        {
            modifiers::markPicks(*mod, m);
            m = pieces::scoped(m, *mod, [&](const geo::Mesh& part) { return mod->apply(part, *mod); });
            geo::pieces::keepRimsSharp(m);
            geo::pieces::holdJoints(m, joints, true);
        }
    geo::pieces::holdJoints(m, joints, false);
    return m;
}

/** Only the faces of m that keep accepts. */
geo::Mesh onlyFaces(const geo::Mesh& m, const std::function<bool(Index)>& keep)
{
    geo::Mesh out = m;
    for (Index f = 0; f < out.faceCapacity(); ++f)
        if (out.faceValid(f) && !keep(f))
            out.removeFace(f);
    out.removeAllLoose();
    out.compact();
    return out;
}

/** The modifier's result; with withHidden the pieces hidden for the viewport stay in, as a commit keeps them. */
geo::Mesh piecesResult(const geo::Mesh& input, const Node& n, bool withHidden)
{
    LILA_ZONE();

    std::shared_ptr<const PieceTable> t = tableOf(n);
    auto info = [&](int id) -> const PieceInfo* { return t && id >= 0 && size_t(id) < t->pieces.size() ? &t->pieces[size_t(id)] : nullptr; };
    bool anyCap = false, anyHidden = false;
    if (t)
        for (const PieceInfo& p : t->pieces)
        {
            anyCap = anyCap || p.cap;
            anyHidden = anyHidden || (p.hidden && !withHidden);
        }
    // With modifiers under Pieces, caps are made on the base and run through them, so they bevel and subdivide like
    // the rest of the mesh; the pieces' own surfaces still come from the whole mesh.
    const std::optional<StackBelow> below = anyCap ? stackBelow(n) : std::nullopt;
    const bool throughStack = below && (!below->mods.empty() || storedCaps(n, *below->base));
    // A stepped seam is cut into the base, so the whole mesh goes through the modifiers with it: only then do both sides
    // of it, and the caps, come out with the same points along it.
    Parted made = throughStack ? parted(n, *below->base) : Parted{};
    if (!made.joints.joints.empty())
        made.mesh = runStack(std::move(made.mesh), below->mods, made.joints.joints);
    else
        made = parted(n, input);
    const geo::Mesh& in = made.mesh;
    if (!in.faceAttrs().has(geo::pieces::kLayer) || (geo::pieces::used(in).size() < 2 && !anyCap && !anyHidden))
        return in;
    geo::pieces::SplitOptions o;
    o.capped = [&](int id) { const PieceInfo* p = info(id); return p && p->cap; };
    o.profile = [&](int id) {
        const PieceInfo* p = info(id);
        return p ? geo::pieces::CapProfile{p->capInset, p->capHeight} : geo::pieces::CapProfile{};
    };
    auto hidden = [&](int id) { const PieceInfo* p = info(id); return !withHidden && p && p->hidden; };
    o.joints = made.joints.joints;
    if (!throughStack)
        return geo::pieces::splitJoined(in, o, hidden);
    auto capped = o.capped;
    o.capped = {};
    geo::Mesh out = geo::pieces::splitJoined(in, o, hidden);
    const geo::Mesh start = cappedPieces(n, *below->base);
    for (int id : geo::pieces::used(start))
    {
        if (!capped(id) || hidden(id))
            continue;
        const geo::Mesh m = runStack(onlyFaces(start, [&](Index f) { return geo::pieces::pieceOf(start, f) == id; }), below->mods);
        std::span<const bool> cap = m.faceAttrs().get<bool>(geo::pieces::kCapLayer);
        geo::Mesh part = onlyFaces(m, [&](Index f) { return f < cap.size() && cap[f]; });
        if (part.numFaces() == 0)
            continue;
        geo::pieces::attach(out, part, id);
    }
    return out;
}


/** The viewport hides the pieces marked hidden; apply, which exports and commits run, keeps every piece. */
class PiecesModifierNode final : public ModifierNode
{
public:
    PiecesModifierNode()
    {
        inAttr = kInMesh;
        enabledAttr = kEnabled;
        outAttr = kOutMesh;
        apply = [](const geo::Mesh& in, const Node& n) { return piecesResult(in, n, true); };
    }

    void compute(const EvalContext&) override
    {
        LILA_ZONE();

        mError.clear();
        const MeshPtr& in = as<MeshPtr>(kInMesh);
        if (!in || !as<bool>(kEnabled) || modifiers::bypassed(in))
        {
            setOutput(kOutMesh, in);
            return;
        }
        try
        {
            setOutput(kOutMesh, MeshPtr(std::make_shared<geo::Mesh>(piecesResult(*modifiers::markedInput(*this, in), *this, false))));
        }
        catch (const std::exception& e)
        {
            log::warn("{}: {}", name(), e.what());
            mError = e.what();
            setOutput(kOutMesh, in);
        }
    }
};

Graph& graph() { return Graph::current(); }

/** A mesh named directly, or the mesh of a piecesModifier. */
NodeId meshOfArg(Graph& g, const std::string& name, const char* cmd)
{
    Node* n = g.find(name);
    if (!n)
        throw CommandError(std::format("{}: no node named {}", cmd, name));
    if (pieces::isPieces(*n))
    {
        const NodeId m = modifiers::meshOf(g, n->id());
        if (m == kNoNode)
            throw CommandError(std::format("{}: {} feeds no mesh", cmd, name));
        return m;
    }
    if (!n->type().isA("mesh"))
        throw CommandError(std::format("{}: {} is not a mesh", cmd, name));
    return instancing::root(g, n->id());
}

/** The mesh's piecesModifier, added at the top of its stack when it has none. */
NodeId ensureModifier(Graph& g, NodeId mesh)
{
    if (NodeId m = pieces::find(g, mesh); m != kNoNode)
        return m;
    const NodeId mod = modifiers::add(g, mesh, "pieces", json::object());
    // Piece numbers left in the base by a Pieces modifier since deleted have no names or settings: start over.
    const PlugRef base = modifiers::editPlug(g, mesh);
    g.evaluate();
    if (const MeshPtr& m = std::get<MeshPtr>(g.storedValue(base)); m && m->faceAttrs().has(geo::pieces::kLayer))
    {
        auto fresh = std::make_shared<geo::Mesh>(*m);
        fresh->faceAttrs().remove(geo::pieces::kLayer);
        g.setValue(base, MeshPtr(std::move(fresh)));
    }
    return mod;
}

void storeTable(Graph& g, NodeId mod, std::vector<PieceInfo> t)
{
    auto d = std::make_shared<PieceTable>();
    d->pieces = std::move(t);
    g.setValue({mod, kPieces, -1}, DataPtr(std::move(d)));
}

geo::Mesh storedBase(Graph& g, const PlugRef& p)
{
    g.evaluate();
    const MeshPtr& m = std::get<MeshPtr>(g.storedValue(p));
    return m ? *m : geo::Mesh();
}

/**
 * Drops pieces no face uses and numbers the rest from 0, so a split leaves exactly the pieces it made. A split plane's
 * piece is kept (its faces come from the plane, not the base), and morph targets scoped to a dropped piece go back to all.
 */
void compactPieces(Graph& g, NodeId mesh, NodeId mod, geo::Mesh& m, std::vector<PieceInfo>& t)
{
    const std::vector<size_t> counts = geo::pieces::faceCounts(m);
    const bool byPlane = g.source({mod, kPlaneMatrix, -1}).has_value();
    const int planeId = byPlane ? int(g.node(mod)->as<int64_t>(kPlaneAbove)) : -1;
    const size_t n = std::max(counts.size(), t.size());
    std::vector<int> remap(n, -1);
    std::vector<PieceInfo> kept;
    for (size_t i = 0; i < n; ++i)
        if ((i < counts.size() && counts[i] > 0) || int(i) == planeId)
        {
            remap[i] = int(kept.size());
            kept.push_back(i < t.size() ? t[i] : PieceInfo{pieces::pieceName({}, int(i))});
        }
    bool same = kept.size() == n;
    for (size_t i = 0; same && i < n; ++i)
        same = remap[i] == int(i);
    if (same)
        return;
    std::span<int32_t> ids = m.faceAttrs().getOrAdd<int32_t>(geo::pieces::kLayer);
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f) && size_t(ids[f]) < remap.size() && remap[size_t(ids[f])] >= 0)
            ids[f] = remap[size_t(ids[f])];
    t = std::move(kept);
    if (byPlane)
        g.setValue({mod, kPlaneAbove, -1}, int64_t(remap[size_t(planeId)]));
    if (const NodeId morph = morphs::find(g, mesh); morph != kNoNode)
        for (NodeId tn : morphs::targetNodes(g, morph))
        {
            const int64_t p = g.node(tn)->as<int64_t>(morphs::kPiece);
            if (p >= 0)
                g.setValue({tn, morphs::kPiece, -1}, int64_t(size_t(p) < remap.size() ? remap[size_t(p)] : -1));
        }
}

int nextId(const geo::Mesh& m)
{
    const std::vector<int> ids = geo::pieces::used(m);
    return ids.empty() ? 1 : ids.back() + 1;
}

/** A name no other piece of the table has. */
std::string uniqueName(const std::vector<PieceInfo>& t, std::string want, int except)
{
    auto taken = [&](const std::string& s) {
        for (size_t i = 0; i < t.size(); ++i)
            if (int(i) != except && t[i].name == s)
                return true;
        return false;
    };
    if (!taken(want))
        return want;
    for (int k = 2;; ++k)
        if (std::string s = std::format("{} {}", want, k); !taken(s))
            return s;
}

int pieceArg(const std::vector<PieceInfo>& t, const json& v, const char* cmd)
{
    if (v.is_number_integer())
        return v.get<int>();
    if (v.is_string())
    {
        const std::string s = v.get<std::string>();
        for (size_t i = 0; i < t.size(); ++i)
            if (t[i].name == s)
                return int(i);
        try
        {
            size_t used = 0;
            const int id = std::stoi(s, &used);
            if (used == s.size())
                return id;
        }
        catch (const std::exception&)
        {
        }
        throw CommandError(std::format("{}: no piece named {}", cmd, s));
    }
    throw CommandError(std::format("{}: piece is a name or an id", cmd));
}

json planeName(Graph& g, NodeId mod)
{
    if (mod == kNoNode)
        return nullptr;
    const auto src = g.source({mod, kPlaneMatrix, -1});
    return src && g.node(src->node) ? json(g.node(src->node)->path()) : json();
}

json describe(Graph& g, NodeId mesh)
{
    const NodeId mod = pieces::find(g, mesh);
    MeshPtr cage = modifiers::cage(g, mesh);
    const std::vector<size_t> counts = cage ? geo::pieces::faceCounts(*cage) : std::vector<size_t>{};
    const std::vector<PieceInfo> t = mod != kNoNode ? pieces::table(g, mod, counts.size()) : std::vector<PieceInfo>{};
    const std::vector<int> failed = mod != kNoNode ? pieces::jointsFailed(g, mod) : std::vector<int>{};
    json list = json::array();
    for (size_t i = 0; i < std::max(t.size(), counts.size()); ++i)
    {
        const size_t faces = i < counts.size() ? counts[i] : 0;
        const PieceInfo info = i < t.size() ? t[i] : PieceInfo{pieces::pieceName(t, int(i))};
        list.push_back({{"id", i}, {"name", info.name}, {"faces", faces}, {"cap", info.cap}, {"capInset", info.capInset}, {"capHeight", info.capHeight},
                        {"capSides", info.capLongSides ? "long" : "all"}, {"capSidesFailed", std::ranges::find(failed, int(i)) != failed.end()},
                        {"collision", info.collision}, {"hidden", info.hidden}});
    }
    return {{"mesh", g.node(mesh)->path()},
            {"modifier", mod != kNoNode ? json(g.node(mod)->path()) : json()},
            {"layout", mod != kNoNode ? kLayoutNames[size_t(pieces::layout(g, mod))] : "separateMeshes"},
            {"pieces", list},
            {"plane", planeName(g, mod)},
            {"seamEdges", cage ? geo::pieces::seamEdges(*cage).size() : 0},
            {"capUvsOutside", mod != kNoNode && pieces::capUvsOutside(g, mod)}};
}

/** The pieces a morph target's stored offsets move, sorted. */
std::set<int> piecesMoved(const geo::Mesh& m, const MorphDeltas& d)
{
    std::vector<std::set<int>> of(m.pointCapacity());
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            m.forEachFaceCorner(f, [&](Index c) { of[m.cornerPoint(c)].insert(geo::pieces::pieceOf(m, f)); });
    std::set<int> out;
    for (size_t k = 0; k < d.indices.size() && k < d.deltas.size(); ++k)
        if (d.indices[k] < of.size() && glm::length(d.deltas[k]) > 1e-7)
            out.insert(of[d.indices[k]].begin(), of[d.indices[k]].end());
    return out;
}

std::shared_ptr<MorphDeltas> remapDeltas(const MorphDeltas& d, const std::function<Index(uint32_t)>& map)
{
    auto out = std::make_shared<MorphDeltas>();
    for (size_t k = 0; k < d.indices.size() && k < d.deltas.size(); ++k)
        if (const Index p = map(d.indices[k]); p != kInvalid)
        {
            out->indices.push_back(p);
            out->deltas.push_back(d.deltas[k]);
        }
    return out;
}

/** Splits one mesh's base along a world plane: faces on the positive side of each piece it crosses get a piece of their own. */
json splitMesh(Graph& g, NodeId mesh, const glm::dvec3& origin, const glm::dvec3& normal, double tolerance, const std::vector<std::string>& names)
{
    Node& n = *g.node(mesh);
    const glm::dmat4 world = n.as<glm::dmat4>(Transform::kWorldMatrix);
    const glm::dvec3 o = glm::dvec3(glm::inverse(world) * glm::dvec4(origin, 1.0));
    const glm::dvec3 dir = glm::normalize(glm::transpose(glm::dmat3(world)) * normal);

    const NodeId mod = ensureModifier(g, mesh);
    const PlugRef base = modifiers::editPlug(g, mesh);
    geo::Mesh m = storedBase(g, base);
    const Index before = m.pointCapacity();
    geo::cutAlongPlane(m, o, dir, tolerance);
    const Index added = m.pointCapacity() - before;
    if (m.pointCapacity() != before && (skin::find(g, mesh) != kNoNode || morphs::find(g, mesh) != kNoNode))
        throw CommandError(std::format("splitPieces: cutting {} adds {} points its skin weights and morph targets don't cover. Select the faces "
                                       "and use Pieces from Selection, or split before binding.",
                                       n.name(), m.pointCapacity() - before));

    std::map<int, std::pair<std::vector<Index>, std::vector<Index>>> sides; // piece -> (below, above)
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
        {
            auto& s = sides[geo::pieces::pieceOf(m, f)];
            (glm::dot(m.faceCentroid(f) - o, dir) > 0.0 ? s.second : s.first).push_back(f);
        }
    std::vector<PieceInfo> t = pieces::table(g, mod);
    const bool fresh = !m.faceAttrs().has(geo::pieces::kLayer);
    int next = nextId(m);
    json made = json::array();
    for (auto& [piece, s] : sides)
    {
        if (s.first.empty() || s.second.empty())
            continue;
        geo::pieces::assign(m, s.first, piece);
        geo::pieces::assign(m, s.second, next);
        if (t.size() <= size_t(next))
            t.resize(size_t(next) + 1);
        for (size_t i = 0; i < t.size(); ++i)
            if (t[i].name.empty())
                t[i].name = pieces::pieceName(t, int(i));
        if (fresh)
        {
            t[size_t(piece)].name = uniqueName(t, names.size() > 0 ? names[0] : "Bottom", piece);
            t[size_t(next)].name = uniqueName(t, names.size() > 1 ? names[1] : "Top", next);
        }
        else
            t[size_t(next)].name = uniqueName(t, names.size() > 1 ? names[1] : t[size_t(piece)].name + " Top", next);
        made.push_back(t[size_t(next)].name);
        ++next;
    }
    if (made.empty())
        throw CommandError(std::format("splitPieces: the plane doesn't cross {}", n.name()));
    compactPieces(g, mesh, mod, m, t);
    g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
    storeTable(g, mod, std::move(t));
    return {{"mesh", n.path()}, {"newPieces", made}, {"addedPoints", int64_t(added)}};
}

/**
 * The selected faces of each mesh become a new piece, or move into `into`. The rest of a mesh without pieces is named
 * baseName (Base when empty).
 */
json fromSelection(Graph& g, const std::string& name, const json* into, const std::string& baseName, const char* cmd)
{
    const ComponentMode from = components::mode();
    if (from == ComponentMode::Object)
        throw CommandError(std::format("{}: select the faces for the piece", cmd));
    json out = json::array();
    for (const auto& [node, ids] : components::selected(from))
    {
        Node* n = g.node(node);
        if (!n || !n->type().isA("mesh"))
            continue;
        MeshPtr cage = modifiers::cage(g, node);
        if (!cage)
            continue;
        const components::Ids faces = components::convert(*cage, from, ids, ComponentMode::Face);
        if (faces.empty())
            continue;
        const NodeId mod = ensureModifier(g, node);
        const PlugRef base = modifiers::editPlug(g, node);
        geo::Mesh m = storedBase(g, base);
        std::vector<PieceInfo> t = pieces::table(g, mod);
        if (t.empty())
            t.push_back({.name = baseName.empty() ? "Bottom" : baseName});
        const int id = into ? pieceArg(t, *into, cmd) : nextId(m);
        if (!m.faceAttrs().has(geo::pieces::kLayer))
            geo::pieces::assign(m, {}, 0);
        std::vector<Index> sel(faces.begin(), faces.end());
        geo::pieces::assign(m, sel, id);
        if (t.size() <= size_t(id))
            t.resize(size_t(id) + 1);
        if (!into || t[size_t(id)].name.empty())
            t[size_t(id)].name = uniqueName(t, !name.empty() ? name : "Top", id);
        for (size_t i = 0; i < t.size(); ++i)
            if (t[i].name.empty())
                t[i].name = pieces::pieceName({}, int(i));
        const std::string made = t[size_t(id)].name;
        compactPieces(g, node, mod, m, t);
        g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
        out.push_back({{"mesh", n->path()}, {"piece", made}, {"faces", sel.size()}});
        storeTable(g, mod, std::move(t));
    }
    if (out.empty())
        throw CommandError(std::format("{}: select faces on a mesh", cmd));
    return out;
}

/**
 * Splits one mesh's base along world plane discs, as the Split Mesh tool places them: a plane cuts within its radius, or
 * within the cross-section loop around its origin when the radius is 0. Each region the cuts close off from the rest of
 * its piece becomes a piece; the region furthest behind the first plane keeps the old piece. Shells no cut touches join
 * the nearest region.
 */
json splitMeshByDiscs(Graph& g, NodeId mesh, const std::vector<split::Plane>& world, double tolerance, const std::vector<std::string>& names)
{
    Node& n = *g.node(mesh);
    const glm::dmat4 w = n.as<glm::dmat4>(Transform::kWorldMatrix);
    const glm::dmat4 inv = glm::inverse(w);
    const NodeId mod = ensureModifier(g, mesh);
    const PlugRef base = modifiers::editPlug(g, mesh);
    geo::Mesh m = storedBase(g, base);
    const Index before = m.pointCapacity();
    const double scale = std::cbrt(std::abs(glm::determinant(glm::dmat3(w))));

    struct Disc
    {
        glm::dvec3 o, n;
        double r;
    };
    std::vector<Disc> discs;
    for (const split::Plane& pw : world)
    {
        Disc d{glm::dvec3(inv * glm::dvec4(pw.origin, 1.0)), glm::normalize(glm::transpose(glm::dmat3(w)) * pw.normal), 0.0};
        split::Plane local{d.o, d.n, pw.radius > 0.0 ? pw.radius / std::max(scale, 1e-12) : 0.0};
        d.r = pw.radius < 0.0 ? std::numeric_limits<double>::infinity() : local.radius > 0.0 ? local.radius : split::fitRadius(m, local);
        if (d.r <= 0.0)
            throw CommandError(std::format("splitPieces: a plane at {:.1f}, {:.1f}, {:.1f} misses {}", pw.origin.x, pw.origin.y, pw.origin.z, n.name()));
        discs.push_back(d);
        geo::cutAlongPlane(m, d.o, d.n, tolerance, [&](const glm::dvec3& x) { return glm::length(x - d.o) <= d.r; });
    }
    if (m.pointCapacity() != before && (skin::find(g, mesh) != kNoNode || morphs::find(g, mesh) != kNoNode))
        throw CommandError(std::format("splitPieces: cutting {} adds {} points its skin weights and morph targets don't cover. Move the plane "
                                       "onto an edge loop, use by=selection, or split before binding.",
                                       n.name(), m.pointCapacity() - before));

    // Edges on a disc with their faces either side of it close regions off, as do the seams between pieces.
    std::vector<uint8_t> block(m.edgeCapacity(), 0), cut(m.edgeCapacity(), 0);
    for (Index e : geo::pieces::seamEdges(m))
        block[e] = 1;
    for (Index e = 0; e < m.edgeCapacity(); ++e)
    {
        if (!m.edgeValid(e) || m.edgeFaceCount(e) != 2)
            continue;
        const glm::dvec3 a = m.position(m.edgePoint(e, 0)), b = m.position(m.edgePoint(e, 1));
        const Index c = m.edgeCorner(e);
        const glm::dvec3 f0 = m.faceCentroid(m.cornerFace(c)), f1 = m.faceCentroid(m.cornerFace(m.cornerRadial(c)));
        for (const Disc& d : discs)
            if (std::abs(glm::dot(a - d.o, d.n)) <= tolerance && std::abs(glm::dot(b - d.o, d.n)) <= tolerance && glm::length(a - d.o) <= d.r &&
                glm::length(b - d.o) <= d.r && glm::dot(f0 - d.o, d.n) * glm::dot(f1 - d.o, d.n) < 0.0)
            {
                block[e] = cut[e] = 1;
                break;
            }
    }
    std::vector<Index> region;
    const Index count = geo::faceComponents(m, region, block);
    struct Region
    {
        int piece = 0;
        bool touched = false;
        glm::dvec3 sum{0.0};
        size_t faces = 0;
        std::vector<Index> list;
    };
    std::vector<Region> regions(count);
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f) || region[f] == kInvalid)
            continue;
        Region& r = regions[region[f]];
        r.piece = geo::pieces::pieceOf(m, f);
        r.sum += m.faceCentroid(f);
        ++r.faces;
        r.list.push_back(f);
        m.forEachFaceCorner(f, [&](Index c) { r.touched = r.touched || cut[m.cornerEdge(c)]; });
    }
    auto centroid = [&](const Region& r) { return r.sum / double(std::max<size_t>(r.faces, 1)); };
    // A shell no cut reaches (an eye in a head) joins the nearest region that was cut, in its own piece.
    for (Region& r : regions)
    {
        if (r.touched || r.list.empty())
            continue;
        double best = std::numeric_limits<double>::max();
        Region* into = nullptr;
        for (Region& o : regions)
            if (o.touched && o.piece == r.piece)
                if (const double dd = glm::length(centroid(o) - centroid(r)); dd < best)
                {
                    best = dd;
                    into = &o;
                }
        if (into)
        {
            into->list.insert(into->list.end(), r.list.begin(), r.list.end());
            r.list.clear();
        }
    }
    std::map<int, std::vector<Region*>> byPiece;
    for (Region& r : regions)
        if (!r.list.empty())
            byPiece[r.piece].push_back(&r);

    std::vector<PieceInfo> t = pieces::table(g, mod);
    const bool fresh = !m.faceAttrs().has(geo::pieces::kLayer);
    int next = nextId(m);
    json made = json::array();
    for (auto& [piece, list] : byPiece)
    {
        if (list.size() < 2)
            continue;
        const Disc& d0 = discs.front();
        Region* keep = *std::min_element(list.begin(), list.end(), [&](Region* a, Region* b) {
            return glm::dot(centroid(*a) - d0.o, d0.n) < glm::dot(centroid(*b) - d0.o, d0.n);
        });
        if (t.size() <= size_t(piece))
            t.resize(size_t(piece) + 1);
        if (fresh)
            t[size_t(piece)].name = uniqueName(t, names.size() > 0 && !names[0].empty() ? names[0] : (list.size() == 2 ? "Bottom" : "Base"), piece);
        size_t k = 1;
        for (Region* r : list)
        {
            if (r == keep)
                continue;
            geo::pieces::assign(m, r->list, next);
            if (t.size() <= size_t(next))
                t.resize(size_t(next) + 1);
            std::string want = k < names.size() && !names[k].empty() ? names[k] : (fresh && list.size() == 2 ? "Top" : std::format("Part {}", next));
            t[size_t(next)].name = uniqueName(t, want, next);
            made.push_back(t[size_t(next)].name);
            ++next;
            ++k;
        }
    }
    if (made.empty())
        throw CommandError(std::format("splitPieces: the planes don't cut {} into separate parts", n.name()));
    if (!m.faceAttrs().has(geo::pieces::kLayer))
        geo::pieces::assign(m, {}, 0);
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i].name.empty())
            t[i].name = pieces::pieceName({}, int(i));
    const Index added = m.pointCapacity() - before;
    compactPieces(g, mesh, mod, m, t);
    g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
    storeTable(g, mod, std::move(t));
    return {{"mesh", n.path()}, {"newPieces", made}, {"addedPoints", int64_t(added)}};
}

/**
 * A mesh can't feed its own world matrix into its stack (the graph would loop), so each plane-following Pieces modifier
 * stores it, and this puts it right after anything moves. Runs from the main queue, outside undo: it is derived data.
 */
void refreshMeshMatrices(Graph& g)
{
    const std::vector<Node*>& mods = sceneIndex::ofType(g, "piecesModifier");
    if (mods.empty())
        return;
    g.evaluate();
    std::vector<std::pair<NodeId, glm::dmat4>> stale;
    for (const Node* n : mods)
    {
        const NodeId id = n->id();
        if (!g.source({id, kPlaneMatrix, -1}))
            continue;
        const NodeId mesh = modifiers::meshOf(g, id);
        if (mesh == kNoNode)
            continue;
        const glm::dmat4 w = g.node(mesh)->as<glm::dmat4>(Transform::kWorldMatrix);
        if (w != n->as<glm::dmat4>(kMeshMatrix))
            stale.push_back({id, w});
    }
    if (stale.empty())
        return;
    UndoStack& undo = UndoStack::get();
    const bool was = undo.enabled();
    undo.setEnabled(false);
    for (const auto& [id, w] : stale)
        g.setValue({id, kMeshMatrix, -1}, w);
    undo.setEnabled(was);
}

void watchMeshMatrices(Graph& g)
{
    static std::set<Graph*> watched;
    if (!watched.insert(&g).second)
        return;
    static bool queued = false;
    g.addListener([&g](Change c, NodeId) {
        if (c == Change::Selection || queued || sceneIndex::ofType(g, "piecesModifier").empty())
            return;
        queued = true;
        mainq::post("pieces mesh matrices", [&g] {
            queued = false;
            refreshMeshMatrices(g);
        });
    });
}

/** Connects a split plane to the mesh's Pieces modifier, adding it when missing. Returns the modifier. */
NodeId assignPlane(Graph& g, NodeId plane, NodeId mesh)
{
    const NodeId mod = ensureModifier(g, mesh);
    for (int attr : {kPlaneMatrix, kPlaneWidth, kPlaneLength, kPlaneUnbound})
        if (g.source({mod, attr, -1}))
            g.disconnect({mod, attr, -1});
    MeshPtr cage = modifiers::cage(g, mesh);
    std::vector<PieceInfo> t = pieces::table(g, mod);
    // The plane's side is a piece of its own, after any the mesh has.
    const int above = cage && cage->faceAttrs().has(geo::pieces::kLayer) ? nextId(*cage) : 1;
    if (t.empty())
        t.push_back({.name = "Bottom"});
    if (t.size() <= size_t(above))
        t.resize(size_t(above) + 1);
    if (t[size_t(above)].name.empty())
        t[size_t(above)].name = uniqueName(t, "Top", above);
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i].name.empty())
            t[i].name = pieces::pieceName({}, int(i));
    storeTable(g, mod, std::move(t));
    g.setValue({mod, kPlaneAbove, -1}, int64_t(above));
    g.connect({plane, Transform::kWorldMatrix, -1}, {mod, kPlaneMatrix, -1});
    g.connect({plane, kWidth, -1}, {mod, kPlaneWidth, -1});
    g.connect({plane, kLength, -1}, {mod, kPlaneLength, -1});
    g.connect({plane, kUnbound, -1}, {mod, kPlaneUnbound, -1});
    g.evaluate();
    g.setValue({mod, kMeshMatrix, -1}, g.node(mesh)->as<glm::dmat4>(Transform::kWorldMatrix));
    watchMeshMatrices(g);
    return mod;
}

/** Which faces of an appended mesh were the cap on a seam: runs of faces on welded points whose every border edge has 3+ faces. */
std::vector<std::vector<Index>> capRegions(const geo::Mesh& m, const std::vector<char>& welded)
{
    std::vector<char> candidate(m.faceCapacity(), 0);
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        bool all = true;
        m.forEachFaceCorner(f, [&](Index c) { all = all && welded[m.cornerPoint(c)]; });
        candidate[f] = all;
    }
    std::vector<char> seen(m.faceCapacity(), 0);
    std::vector<std::vector<Index>> out;
    for (Index f0 = 0; f0 < m.faceCapacity(); ++f0)
    {
        if (!candidate[f0] || seen[f0])
            continue;
        std::vector<Index> region{f0}, stack{f0};
        seen[f0] = 1;
        const int piece = geo::pieces::pieceOf(m, f0);
        while (!stack.empty())
        {
            const Index f = stack.back();
            stack.pop_back();
            m.forEachFaceCorner(f, [&](Index c) {
                m.forEachEdgeCorner(m.cornerEdge(c), [&](Index o) {
                    const Index g = m.cornerFace(o);
                    if (candidate[g] && !seen[g] && geo::pieces::pieceOf(m, g) == piece)
                    {
                        seen[g] = 1;
                        region.push_back(g);
                        stack.push_back(g);
                    }
                });
            });
        }
        std::set<Index> inRegion(region.begin(), region.end());
        bool cap = true;
        for (Index f : region)
            m.forEachFaceCorner(f, [&](Index c) {
                const Index e = m.cornerEdge(c);
                int mine = 0;
                m.forEachEdgeCorner(e, [&](Index o) { mine += inRegion.count(m.cornerFace(o)) ? 1 : 0; });
                if (mine == 1 && m.edgeFaceCount(e) < 3)
                    cap = false;
            });
        if (cap)
            out.push_back(std::move(region));
    }
    return out;
}

std::string commonPrefix(const std::vector<std::string>& names)
{
    if (names.empty())
        return {};
    std::string p = names.front();
    for (const std::string& s : names)
    {
        size_t k = 0;
        while (k < p.size() && k < s.size() && p[k] == s[k])
            ++k;
        p.resize(k);
    }
    while (!p.empty() && (p.back() == '_' || p.back() == ' ' || p.back() == '-'))
        p.pop_back();
    return p;
}

json combine(Graph& g, const std::vector<NodeId>& meshes, double tolerance)
{
    LILA_ZONE();

    g.evaluate();
    Node& first = *g.node(meshes.front());
    const glm::dmat4 toFirst = glm::inverse(first.as<glm::dmat4>(Transform::kWorldMatrix));
    const NodeId firstSkin = skin::find(g, first.id());
    NodeId firstMorph = morphs::find(g, first.id());

    std::vector<std::string> shortNames;
    for (NodeId id : meshes)
        shortNames.push_back(g.node(id)->name());
    const std::string prefix = commonPrefix(shortNames);
    auto pieceLabel = [&](const std::string& s) {
        std::string r = prefix.empty() ? s : s.substr(std::min(s.size(), prefix.size()));
        while (!r.empty() && (r.front() == '_' || r.front() == ' ' || r.front() == '-'))
            r.erase(r.begin());
        return r.empty() ? s : r;
    };

    for (size_t k = 1; k < meshes.size(); ++k)
    {
        const bool otherSkin = skin::find(g, meshes[k]) != kNoNode;
        if (otherSkin && firstSkin == kNoNode)
            throw CommandError(std::format("combineAsPieces: {} is skinned and {} isn't. Put the skinned mesh first.", g.node(meshes[k])->name(),
                                           first.name()));
        if (!otherSkin && firstSkin != kNoNode)
            throw CommandError(std::format("combineAsPieces: {} has no skin. Bind it to {}'s joints first.", g.node(meshes[k])->name(), first.name()));
    }

    NodeId mod = ensureModifier(g, first.id());
    const PlugRef basePlug = modifiers::editPlug(g, first.id());
    geo::Mesh m = storedBase(g, basePlug);
    const Index firstPoints = m.pointCapacity();
    const bool firstHadPieces = m.faceAttrs().has(geo::pieces::kLayer);
    if (!firstHadPieces)
        geo::pieces::assign(m, {}, 0);

    std::vector<PieceInfo> t = firstHadPieces ? pieces::table(g, mod) : std::vector<PieceInfo>{};
    if (t.empty())
        t.push_back({pieceLabel(first.name())});

    struct Part
    {
        NodeId node = kNoNode;
        Index offset = 0, count = 0;
        int piece = 0;
        std::vector<Index> boundary;
    };
    std::vector<Part> parts;
    std::vector<Index> weldTo; // per point of m: kInvalid, or the earlier point it welds onto
    weldTo.assign(firstPoints, kInvalid);
    for (size_t k = 1; k < meshes.size(); ++k)
    {
        Node& other = *g.node(meshes[k]);
        MeshPtr cage = modifiers::cage(g, other.id());
        if (!cage)
            throw CommandError(std::format("combineAsPieces: {} has no mesh", other.name()));
        geo::Mesh om = *cage;
        geo::transformMesh(om, toFirst * other.as<glm::dmat4>(Transform::kWorldMatrix));
        const int id = nextId(m);
        std::vector<Index> all;
        for (Index f = 0; f < om.faceCapacity(); ++f)
            if (om.faceValid(f))
                all.push_back(f);
        {
            std::vector<int> old(om.faceCapacity(), 0);
            for (Index f : all)
                old[f] = geo::pieces::pieceOf(om, f);
            std::span<int32_t> ids = om.faceAttrs().getOrAdd<int32_t>(geo::pieces::kLayer);
            for (Index f : all)
                ids[f] = id + old[f];
        }
        Part p;
        p.node = other.id();
        p.piece = id;
        for (Index q = 0; q < om.pointCapacity(); ++q)
            if (om.pointValid(q) && om.isBoundaryPoint(q))
                p.boundary.push_back(q);
        p.offset = m.append(om);
        p.count = om.pointCapacity();
        for (int sub : geo::pieces::used(om))
        {
            if (t.size() <= size_t(sub))
                t.resize(size_t(sub) + 1);
            t[size_t(sub)].name = uniqueName(t, pieceLabel(other.name()), sub);
        }
        // Weld onto the points of the meshes before it, by a grid of cells the size of the tolerance.
        auto cell = [&](const glm::dvec3& v) { return glm::i64vec3(glm::floor(v / std::max(tolerance, 1e-9))); };
        struct Hash
        {
            size_t operator()(const glm::i64vec3& c) const { return size_t(c.x * 73856093 ^ c.y * 19349663 ^ c.z * 83492791); }
        };
        std::unordered_map<glm::i64vec3, std::vector<Index>, Hash> grid;
        for (Index q = 0; q < p.offset; ++q)
            if (m.pointValid(q) && weldTo[q] == kInvalid)
                grid[cell(m.position(q))].push_back(q);
        weldTo.resize(m.pointCapacity(), kInvalid);
        for (Index q = p.offset; q < p.offset + p.count; ++q)
        {
            if (!m.pointValid(q))
                continue;
            const glm::i64vec3 c = cell(m.position(q));
            double best = tolerance;
            for (int dx = -1; dx <= 1; ++dx)
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dz = -1; dz <= 1; ++dz)
                        if (auto it = grid.find(c + glm::i64vec3(dx, dy, dz)); it != grid.end())
                            for (Index r : it->second)
                                if (const double d = glm::length(m.position(r) - m.position(q)); d <= best)
                                {
                                    best = d;
                                    weldTo[q] = r;
                                }
        }
        parts.push_back(std::move(p));
    }

    json report = json::array();
    std::vector<char> welded(m.pointCapacity(), 0);
    for (const Part& p : parts)
    {
        size_t count = 0, gaps = 0;
        for (Index q = p.offset; q < p.offset + p.count; ++q)
            if (weldTo[q] != kInvalid)
            {
                ++count;
                welded[weldTo[q]] = 1;
            }
        for (Index q : p.boundary)
            if (weldTo[q + p.offset] == kInvalid)
                ++gaps;
        if (count == 0)
            throw CommandError(std::format("combineAsPieces: {} doesn't touch the meshes before it within {} cm. Raise tolerance if the gap is "
                                           "meant to close.",
                                           g.node(p.node)->name(), tolerance));
        report.push_back({{"mesh", g.node(p.node)->name()}, {"welded", count}, {"openBorderPoints", gaps}});
    }

    // Move each welded point's faces onto the point it welds to.
    for (Index q = 0; q < weldTo.size(); ++q)
    {
        if (weldTo[q] == kInvalid)
            continue;
        for (Index f : m.pointFaces(q))
        {
            std::vector<Index> pts = m.facePoints(f);
            for (Index& v : pts)
                if (v == q)
                    v = weldTo[q];
            m.setFacePoints(f, pts);
        }
    }
    m.removeAllLoose();

    std::set<int> cappedPieces;
    size_t capFaces = 0;
    for (const std::vector<Index>& region : capRegions(m, welded))
    {
        cappedPieces.insert(geo::pieces::pieceOf(m, region.front()));
        for (Index f : region)
            m.removeFace(f);
        capFaces += region.size();
    }
    m.removeAllLoose();
    geo::MeshRemap remap;
    m.compact(&remap);
    auto finalPoint = [&](Index q) -> Index {
        const Index to = q < weldTo.size() && weldTo[q] != kInvalid ? weldTo[q] : q;
        return to < remap.points.size() ? remap.points[to] : kInvalid;
    };
    for (int id : cappedPieces)
        if (size_t(id) < t.size())
            t[size_t(id)].cap = true;

    // Weights and morph targets as indexed by each source's own points, read before the base changes.
    WeightTable weights;
    std::vector<WeightTable> otherWeights(parts.size());
    std::vector<std::vector<uint32_t>> otherInfluence(parts.size());
    if (firstSkin != kNoNode)
    {
        weights = skin::table(g, firstSkin);
        for (size_t k = 0; k < parts.size(); ++k)
        {
            const NodeId s = skin::find(g, parts[k].node);
            otherWeights[k] = skin::table(g, s);
            const std::vector<skin::Influence> infs = skin::influences(g, s);
            uint32_t most = 0;
            for (const skin::Influence& inf : infs)
                most = std::max(most, inf.index + 1);
            otherInfluence[k].assign(most, 0);
            for (const skin::Influence& inf : infs)
                if (inf.joint != kNoNode)
                    otherInfluence[k][inf.index] = skin::addInfluence(g, firstSkin, inf.joint);
        }
    }
    struct OtherTarget
    {
        std::string name;
        double weight = 0.0;
        std::shared_ptr<MorphDeltas> deltas;
    };
    std::vector<OtherTarget> incoming;
    std::vector<std::string> skipped;
    for (size_t k = 0; k < parts.size(); ++k)
    {
        const NodeId om = morphs::find(g, parts[k].node);
        if (om == kNoNode)
            continue;
        for (NodeId tn : morphs::targetNodes(g, om))
        {
            const Node& tt = *g.node(tn);
            const auto* d = dynamic_cast<const MorphDeltas*>(tt.as<DataPtr>(morphs::kDeltas).get());
            if (!d || tt.as<MeshPtr>(morphs::kTargetMesh) || tt.as<DataPtr>(morphs::kInBetweens))
            {
                skipped.push_back(tt.as<std::string>(morphs::kMorphName));
                if (!d)
                    continue;
            }
            const Part& p = parts[k];
            incoming.push_back({tt.as<std::string>(morphs::kMorphName), tt.as<double>(morphs::kWeight),
                                remapDeltas(*d, [&](uint32_t q) { return q < p.count ? finalPoint(q + p.offset) : kInvalid; })});
        }
    }

    const size_t finalCount = m.pointCapacity();
    auto shared = std::make_shared<const geo::Mesh>(std::move(m));
    g.setValue(basePlug, MeshPtr(shared));

    if (firstSkin != kNoNode)
    {
        WeightTable merged;
        merged.points.assign(finalCount, {});
        std::vector<char> set(finalCount, 0);
        for (Index p = 0; p < firstPoints && p < weights.points.size(); ++p)
            if (const Index to = finalPoint(p); to != kInvalid)
            {
                merged.points[to] = weights.points[p];
                set[to] = 1;
            }
        for (size_t k = 0; k < parts.size(); ++k)
            for (Index q = 0; q < parts[k].count && q < otherWeights[k].points.size(); ++q)
                if (const Index to = finalPoint(q + parts[k].offset); to != kInvalid && !set[to])
                {
                    for (const WeightTable::Entry& e : otherWeights[k].points[q])
                        if (e.first < otherInfluence[k].size())
                            merged.points[to].push_back({otherInfluence[k][e.first], e.second});
                    set[to] = 1;
                }
        skin::setWeights(g, firstSkin, merged);
    }

    if (!incoming.empty() && firstMorph == kNoNode)
        firstMorph = morphs::create(g, first.id(), "morph");
    if (firstMorph != kNoNode)
    {
        for (NodeId tn : morphs::targetNodes(g, firstMorph))
        {
            Node& tt = *g.node(tn);
            if (const auto* d = dynamic_cast<const MorphDeltas*>(tt.as<DataPtr>(morphs::kDeltas).get()))
                g.setValue({tn, morphs::kDeltas, -1}, DataPtr(remapDeltas(*d, [&](uint32_t p) { return p < firstPoints ? finalPoint(p) : kInvalid; })));
        }
        for (OtherTarget& in : incoming)
        {
            NodeId same = kNoNode;
            for (NodeId tn : morphs::targetNodes(g, firstMorph))
                if (g.node(tn)->as<std::string>(morphs::kMorphName) == in.name)
                    same = tn;
            if (same == kNoNode)
            {
                morphs::addTarget(g, firstMorph, in.name, in.deltas, in.weight);
                continue;
            }
            const auto* d = dynamic_cast<const MorphDeltas*>(g.node(same)->as<DataPtr>(morphs::kDeltas).get());
            auto merged = std::make_shared<MorphDeltas>(d ? *d : MorphDeltas{});
            std::set<uint32_t> have(merged->indices.begin(), merged->indices.end());
            for (size_t k = 0; k < in.deltas->indices.size(); ++k)
                if (have.insert(in.deltas->indices[k]).second)
                {
                    merged->indices.push_back(in.deltas->indices[k]);
                    merged->deltas.push_back(in.deltas->deltas[k]);
                }
            g.setValue({same, morphs::kDeltas, -1}, DataPtr(merged));
        }
        // A target that moves one piece only is scoped to it.
        for (NodeId tn : morphs::targetNodes(g, firstMorph))
            if (const auto* d = dynamic_cast<const MorphDeltas*>(g.node(tn)->as<DataPtr>(morphs::kDeltas).get()))
            {
                const std::set<int> moved = piecesMoved(*shared, *d);
                g.setValue({tn, morphs::kPiece, -1}, int64_t(moved.size() == 1 ? *moved.begin() : -1));
            }
    }

    std::vector<std::string> dropped;
    for (const Part& p : parts)
        if (!modifiers::stack(g, p.node).empty())
            dropped.push_back(g.node(p.node)->name());
    for (const Part& p : parts)
        g.deleteNode(p.node);
    if (!prefix.empty() && prefix != first.name())
        g.rename(first.id(), prefix);
    storeTable(g, mod, std::move(t));
    g.select({first.id()});

    json capped = json::array();
    for (int id : cappedPieces)
        capped.push_back(pieces::pieceName(pieces::table(g, mod), id));
    if (!dropped.empty())
        log::warn("combineAsPieces: kept {}'s modifiers. The stacks of {} were dropped", first.name(), [&] {
            std::string s;
            for (const std::string& n : dropped)
                s += (s.empty() ? "" : ", ") + n;
            return s;
        }());
    if (!skipped.empty())
        log::warn("combineAsPieces: {} morph target(s) with live meshes or in-betweens came in as their full shape only", skipped.size());
    return {{"mesh", first.path()}, {"parts", report}, {"capFacesRemoved", capFaces}, {"capped", capped}, {"droppedStacks", dropped}};
}
} // namespace piecesImpl

namespace pieces
{
using namespace piecesImpl;

json PieceTable::toJson() const
{
    json list = json::array();
    for (const PieceInfo& p : pieces)
        list.push_back({{"name", p.name}, {"cap", p.cap}, {"capInset", p.capInset}, {"capHeight", p.capHeight},
                        {"capSides", p.capLongSides ? "long" : "all"}, {"collision", p.collision}, {"hidden", p.hidden}});
    return {{"kind", kind()}, {"pieces", list}};
}

DataPtr PieceTable::fromJson(const json& j)
{
    auto t = std::make_shared<PieceTable>();
    for (const json& p : j.value("pieces", json::array()))
        t->pieces.push_back({.name = p.value("name", ""), .cap = p.value("cap", false), .capInset = p.value("capInset", 0.0),
                             .capHeight = p.value("capHeight", 0.0), .capLongSides = p.value("capSides", "all") == "long",
                             .collision = p.value("collision", true), .hidden = p.value("hidden", false)});
    return t;
}

bool isPieces(const Node& n) { return dynamic_cast<const PiecesModifierNode*>(&n) != nullptr; }

std::vector<int> jointsFailed(Graph& g, NodeId modifier)
{
    const Node* n = g.node(modifier);
    const std::vector<PieceInfo> t = n && isPieces(*n) ? table(g, modifier) : std::vector<PieceInfo>{};
    if (std::ranges::none_of(t, [](const PieceInfo& p) { return p.cap && p.capLongSides; }))
        return {};
    g.evaluate();
    const std::optional<StackBelow> below = stackBelow(*n);
    const MeshPtr base = below ? below->base : n->as<MeshPtr>(kInMesh);
    return base ? parted(*n, *base).joints.failed : std::vector<int>{};
}

MeshPtr jointedThrough(Graph& g, NodeId modifier, NodeId applied)
{
    g.evaluate();
    const Node* n = g.node(modifier);
    const std::optional<StackBelow> below = n && isPieces(*n) && capsAny(*n) ? stackBelow(*n) : std::nullopt;
    if (!below)
        return nullptr;
    const auto last = std::ranges::find(below->mods, applied, [](const ModifierNode* m) { return m->id(); });
    if (last == below->mods.end())
        return nullptr;
    Parted p = parted(*n, *below->base);
    if (p.joints.joints.empty())
        return nullptr;
    return std::make_shared<geo::Mesh>(runStack(std::move(p.mesh), std::span(below->mods.data(), size_t(last - below->mods.begin()) + 1), p.joints.joints));
}

bool capUvsOutside(Graph& g, NodeId modifier)
{
    g.evaluate();
    const Node* n = g.node(modifier);
    const MeshPtr out = n && capsAny(*n) ? n->as<MeshPtr>(kOutMesh) : nullptr;
    return out && geo::pieces::capUvsOutside(*out);
}

MeshPtr wireCage(Graph& g, NodeId mesh)
{
    const MeshPtr cage = modifiers::cage(g, mesh);
    const NodeId mod = find(g, mesh);
    if (mod == kNoNode || !cage)
        return cage;
    const Node& n = *g.node(mod);
    const MeshPtr& result = n.as<MeshPtr>(kOutMesh);
    const std::optional<StackBelow> below = stackBelow(n);
    if (!result || !n.as<bool>(kEnabled) || modifiers::bypassed(n.as<MeshPtr>(kInMesh)) || !below)
        return cage;
    if (std::ranges::none_of(below->mods, [](const ModifierNode* m) { return m->as<bool>(m->enabledAttr); }))
        return result;

    struct Built
    {
        std::weak_ptr<const geo::Mesh> cage, result;
        MeshPtr wire;
    };
    // By the modifier's result, which is a new mesh after any change to what it is made from.
    static auto& cache = *new std::unordered_map<const geo::Mesh*, Built>();
    if (const auto it = cache.find(result.get()); it != cache.end() && it->second.result.lock() == result && it->second.cage.lock() == cage)
        return it->second.wire;
    std::erase_if(cache, [](const auto& kv) { return kv.second.result.expired() || kv.second.cage.expired(); });

    const std::vector<PieceInfo> t = table(g, mod);
    auto hidden = [&](int id) { return id >= 0 && size_t(id) < t.size() && t[size_t(id)].hidden; };
    const geo::Mesh cut = parted(n, *cage).mesh;
    const geo::Mesh caps = capsAny(n) ? cappedPieces(n, *cage) : geo::Mesh();
    const std::vector<int> capped = geo::pieces::used(caps);
    auto isCapped = [&](int id) { return std::ranges::find(capped, id) != capped.end(); };
    geo::Mesh wire = onlyFaces(cut, [&](Index f) {
        const int id = geo::pieces::pieceOf(cut, f);
        return !hidden(id) && !isCapped(id);
    });
    wire.append(onlyFaces(caps, [&](Index f) { return !hidden(geo::pieces::pieceOf(caps, f)); }));
    const MeshPtr out = std::make_shared<const geo::Mesh>(std::move(wire));
    cache[result.get()] = {cage, result, out};
    return out;
}

bool capsAny(const Node& n)
{
    if (!isPieces(n))
        return false;
    if (std::shared_ptr<const PieceTable> t = tableOf(n))
        for (const PieceInfo& p : t->pieces)
            if (p.cap)
                return true;
    return false;
}

bool hidesAny(const Node& n)
{
    if (!isPieces(n))
        return false;
    if (std::shared_ptr<const PieceTable> t = tableOf(n))
        for (const PieceInfo& p : t->pieces)
            if (p.hidden)
                return true;
    return false;
}

std::vector<AttrDef> scopeAttrs()
{
    AttrDef piece{.name = "piece", .type = PlugType::Int, .defaultValue = int64_t(-1), .flags = AttrInput | AttrStorable,
                  .doc = "Work on one piece of a mesh with pieces, by id (the Pieces card's order from 0); -1 works on the whole mesh. Put the "
                         "modifier above Pieces, where the pieces and their caps exist.",
                  .minValue = -1.0, .category = "Pieces"};
    AttrDef faces{.name = "pieceFaces", .type = PlugType::Enum, .defaultValue = int64_t(0), .flags = AttrInput | AttrStorable,
                  .enumNames = {"wholePiece", "cap"},
                  .enumDocs = {"Every face of the piece.", "Only the faces its cap made, to extrude or bevel a cap."},
                  .doc = "With piece: the whole piece, or only its cap.", .category = "Pieces"};
    return {piece, faces};
}

bool showsAttr(Graph& g, const Node& n, const std::string& attr)
{
    if (attr != "piece" && attr != "pieceFaces" && attr != "seamLock" && attr != "seamRings")
        return true;
    const NodeType& t = n.type();
    const bool target = t.isA("morphTarget");
    // Other nodes may have a piece attr of their own.
    if (!target && t.attrIndex("pieceFaces") < 0)
        return true;
    const int piece = t.attrIndex("piece");
    if (piece < 0 || n.as<int64_t>(piece) >= 0 || g.source({n.id(), piece, -1}))
        return true;
    const NodeId mesh = modifiers::meshOf(g, target ? morphs::morphOf(g, n.id()) : n.id());
    return mesh != kNoNode && find(g, mesh) != kNoNode;
}

geo::Mesh scoped(const geo::Mesh& in, const Node& modifier, const std::function<geo::Mesh(const geo::Mesh&)>& fn)
{
    const NodeType& t = modifier.type();
    const int pa = t.attrIndex("piece"), fa = t.attrIndex("pieceFaces");
    const int piece = pa >= 0 ? int(modifier.as<int64_t>(pa)) : -1;
    if (piece < 0 || !in.faceAttrs().has(geo::pieces::kLayer))
        return fn(in);
    const bool capOnly = fa >= 0 && modifier.as<int64_t>(fa) == 1;
    std::span<const bool> cap = in.faceAttrs().get<bool>(geo::pieces::kCapLayer);
    std::vector<char> inside(in.faceCapacity(), 0);
    for (geo::Index f = 0; f < in.faceCapacity(); ++f)
        if (in.faceValid(f) && geo::pieces::pieceOf(in, f) == piece)
            inside[f] = !capOnly || (f < cap.size() && cap[f]);
    // The pieces' split normals are stored per corner: faces the modifier makes would copy them wrong, so it runs without
    // them and the part's normals are worked out again from its own result.
    const bool storedNormals = in.cornerAttrs().has(geo::attr::kNormal);
    return geo::pieces::applyToFaces(in, inside, [&](const geo::Mesh& part) {
        if (!storedNormals)
            return fn(part);
        geo::Mesh bare = part;
        bare.cornerAttrs().remove(geo::attr::kNormal);
        bare.cornerAttrs().remove(geo::attr::kTangent);
        geo::Mesh out = fn(bare);
        // Edges the modifier folded sharply shade hard, as the cap's own rim does.
        std::span<bool> hard = out.edgeAttrs().getOrAdd<bool>(geo::attr::kHard);
        const double cosLimit = std::cos(glm::radians(30.0));
        for (geo::Index e = 0; e < out.edgeCapacity(); ++e)
            if (out.edgeValid(e) && out.edgeFaceCount(e) == 2)
            {
                const geo::Index c = out.edgeCorner(e);
                if (glm::dot(out.faceNormal(out.cornerFace(c)), out.faceNormal(out.cornerFace(out.cornerRadial(c)))) < cosLimit)
                    hard[e] = true;
            }
        geo::updateCornerNormals(out);
        return out;
    });
}

MeshPtr capsThrough(Graph& g, NodeId modifier, NodeId applied)
{
    g.evaluate();
    const Node* n = g.node(modifier);
    if (!n || !isPieces(*n) || !capsAny(*n))
        return nullptr;
    const std::optional<StackBelow> below = stackBelow(*n);
    if (!below)
        return nullptr;
    const auto last = std::ranges::find(below->mods, applied, [](const ModifierNode* m) { return m->id(); });
    if (last == below->mods.end())
        return nullptr;
    const geo::Mesh start = cappedPieces(*n, *below->base);
    if (start.numFaces() == 0)
        return nullptr;
    // Each piece on its own, as piecesResult runs them.
    geo::Mesh out;
    for (int id : geo::pieces::used(start))
    {
        geo::Mesh m = runStack(onlyFaces(start, [&](Index f) { return geo::pieces::pieceOf(start, f) == id; }),
                               std::span(below->mods.data(), size_t(last - below->mods.begin()) + 1));
        if (out.empty())
            out = std::move(m);
        else
            out.append(m);
    }
    return std::make_shared<geo::Mesh>(std::move(out));
}

void storeCaps(Graph& g, NodeId modifier, MeshPtr caps)
{
    g.evaluate();
    const std::optional<StackBelow> below = stackBelow(*g.node(modifier));
    if (!below)
        return;
    const Node& n = *g.node(modifier);
    g.setValue({modifier, kCapKey, -1}, json{{"base", capKeyOf(n, *below->base)}, {"plane", capPlaneOf(n)}}.dump());
    g.setValue({modifier, kCapSource, -1}, std::move(caps));
}

void commit(Graph& g, NodeId modifier)
{
    Node* n = g.node(modifier);
    if (!n || !isPieces(*n))
        return;
    const NodeId mesh = modifiers::meshOf(g, modifier);
    if (mesh == kNoNode)
        return;
    g.evaluate();
    const MeshPtr in = n->as<MeshPtr>(kInMesh);
    if (!in)
        return;
    // Worked out while the stack under Pieces is still there: caps are made through it, so baking it first would change them.
    geo::Mesh result = piecesResult(*in, *n, true);
    if (const auto below = g.source({modifier, kInMesh, -1}); below && modifiers::asModifier(g.node(below->node)))
        ops::execute("applyModifier", {{"args", {g.node(below->node)->path()}}});
    const PlugRef base = modifiers::editPlug(g, mesh);
    g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(result))));
    // Caps and the plane's cut are in the mesh now: making them again would double them.
    std::vector<PieceInfo> t = table(g, modifier);
    for (PieceInfo& p : t)
        p.cap = false;
    storeTable(g, modifier, std::move(t));
    g.setValue({modifier, kCapSource, -1}, MeshPtr());
    g.setValue({modifier, kCapKey, -1}, std::string());
    for (int attr : {kPlaneMatrix, kPlaneWidth, kPlaneLength, kPlaneUnbound})
        if (g.source({modifier, attr, -1}))
            g.disconnect({modifier, attr, -1});
}

NodeId find(Graph& g, NodeId mesh)
{
    for (NodeId id : modifiers::stack(g, instancing::root(g, mesh)))
        if (isPieces(*g.node(id)))
            return id;
    return kNoNode;
}

std::string pieceName(const std::vector<PieceInfo>& t, int piece)
{
    if (piece >= 0 && size_t(piece) < t.size() && !t[size_t(piece)].name.empty())
        return t[size_t(piece)].name;
    return std::format("Piece {}", piece + 1);
}

std::vector<PieceInfo> table(Graph& g, NodeId modifier, size_t atLeast)
{
    std::vector<PieceInfo> out;
    if (const Node* n = g.node(modifier); n && isPieces(*n))
        if (std::shared_ptr<const PieceTable> t = tableOf(*n))
            out = t->pieces;
    if (out.size() < atLeast)
        out.resize(atLeast);
    for (size_t i = 0; i < out.size(); ++i)
        if (out[i].name.empty())
            out[i].name = pieceName({}, int(i));
    return out;
}

std::optional<PlaneSplit> planeSplit(Graph& g, NodeId modifier)
{
    g.evaluate();
    const Node* n = g.node(modifier);
    if (!n || !isPieces(*n))
        return std::nullopt;
    return planeOf(*n);
}

Layout layout(Graph& g, NodeId modifier)
{
    const Node* n = g.node(modifier);
    return n && isPieces(*n) ? Layout(std::clamp<int64_t>(n->as<int64_t>(kLayout), 0, 1)) : Layout::SeparateMeshes;
}

void registerTypes()
{
    if (types::find("piecesModifier"))
        return;
    data::registerKind("pieceTable", &PieceTable::fromJson);
    NodeType t;
    t.name = "piecesModifier";
    t.icon = "layers-subtract";
    t.doc = "Splits the mesh into pieces a game hides on their own, such as a door's top half or a character's head. The modifiers below "
            "it run on the whole mesh, so the pieces bevel, subdivide and shade as one. Always last in the stack. Exports write each piece "
            "as its own mesh, or as one mesh with a material slot per piece.";
    AttrDef layoutAttr{.name = "layout", .type = PlugType::Enum, .defaultValue = int64_t(0), .flags = AttrInput | AttrStorable,
                       .enumNames = kLayoutNames,
                       .enumDocs = {"One mesh per piece, named <mesh>_<piece>.",
                                    "One mesh, with a material slot per piece and material named <material>_<piece>."},
                       .doc = "How exports write the pieces."};
    layoutAttr.niceName = "Export As";
    t.ownAttrs = {
        {.name = "inMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrHidden},
        {.name = "enabled", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrStorable,
         .doc = "Show the pieces split in the viewport. Exports split them either way."},
        {.name = "exportEnabled", .type = PlugType::Bool, .defaultValue = false, .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "Off: exporters split by the piece layer themselves, from the whole mesh."},
        {.name = "pieces", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "Each piece's name, cap, collision and viewport visibility."},
        layoutAttr,
        {.name = "outMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrOutput | AttrHidden},
        {.name = "planeMatrix", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrHidden,
         .doc = "A splitPlane's worldMatrix. While connected, faces on its +Y side go to piece planeAbove."},
        {.name = "meshMatrix", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "The mesh's worldMatrix, kept current as the mesh moves, to place the plane in its space."},
        {.name = "planeAbove", .type = PlugType::Int, .defaultValue = int64_t(1), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "The piece the split plane's +Y side goes to."},
        {.name = "planeWidth", .type = PlugType::Float, .defaultValue = 0.0, .flags = AttrInput | AttrHidden, .doc = "The split plane's width."},
        {.name = "planeLength", .type = PlugType::Float, .defaultValue = 0.0, .flags = AttrInput | AttrHidden, .doc = "The split plane's length."},
        {.name = "planeUnbound", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrHidden,
         .doc = "The split plane cuts everywhere rather than within its rectangle."},
        {.name = "capSource", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "The capped pieces as shaped by modifiers since applied, which caps go on from while capKey still describes the mesh."},
        {.name = "capKey", .type = PlugType::String, .defaultValue = std::string(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "The base mesh, cap settings and split plane capSource was made for."},
    };
    t.create = [] { return std::make_unique<PiecesModifierNode>(); };
    types::registerType(std::move(t));

    NodeType plane;
    plane.name = "splitPlane";
    plane.icon = "square-half";
    plane.base = types::find("locator");
    plane.dag = true;
    plane.doc = "A plane that splits the meshes assigned to it into pieces, live: faces on its +Y side go to one piece and the rest to "
                "another. Move it and the meshes split again. One plane can cut a whole level at one height.";
    plane.ownAttrs = {
        Locator::hiddenDrawSize(),
        {.name = "width", .type = PlugType::Float, .defaultValue = 400.0, .flags = AttrInput | AttrStorable | AttrChannelBox,
         .doc = "Size along X, cm. Only faces within the rectangle are split, unless the plane is unbound.", .minValue = 0.0},
        {.name = "length", .type = PlugType::Float, .defaultValue = 400.0, .flags = AttrInput | AttrStorable | AttrChannelBox,
         .doc = "Size along Z, cm.", .minValue = 0.0},
        {.name = "unbound", .type = PlugType::Bool, .defaultValue = false, .flags = AttrInput | AttrStorable | AttrChannelBox,
         .doc = "Cut everywhere, as if the plane went on forever, instead of only within its width and length."},
    };
    plane.create = [] { return std::make_unique<Locator>(); };
    types::registerType(std::move(plane));
}

void registerCommands()
{
    using T = ArgType;
    watchMeshMatrices(Graph::current());

    ops::registerCommand({
        .name = "splitPieces",
        .doc = "Split meshes into pieces a game hides on their own, such as the top half of a door or a character's head. by=selection makes "
               "the selected faces a piece. by=height and by=plane cut along a plane and give the faces above it a piece, cutting faces "
               "that cross it unless an edge loop already lies on it. The modifiers keep running on the whole mesh, so the pieces shade as "
               "one. Returns each mesh's new pieces.",
        .positionalDoc = "meshes",
        .flags = {{"by", "b", T::String, "selection", "selection: the selected faces. height: a level cut at a world height. plane: a cut through origin along normal.",
                   {"selection", "height", "plane"}},
                  {"height", "h", T::Float, 0.0, "by=height: the cut's world height along the scene's up axis, cm."},
                  {"origin", "o", T::Vec3, json::array({0.0, 0.0, 0.0}), "by=plane: a point on the plane, world space."},
                  {"normal", "n", T::Vec3, json::array({0.0, 1.0, 0.0}), "by=plane: the plane's normal, world space. Faces on its side get the new piece."},
                  {"names", "", T::String, nullptr,
                   "Piece names, comma separated: below and above a cut, or the rest and the selection. Default: Bottom,Top."},
                  {"tolerance", "", T::Float, 0.01, "Points this close to the plane count as on it, cm.", {}, {}, 0.0},
                  {"planes", "", T::List, nullptr,
                   "by=plane: discs as the Split Pieces tool places them, [{origin, normal, radius}] in world space, instead of origin and "
                   "normal. A radius of 0 cuts within the cross-section loop around the origin, and -1 cuts everywhere."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            g.evaluate();
            std::vector<std::string> names;
            if (a.has("names"))
            {
                std::string s = a.get<std::string>("names");
                for (size_t start = 0;;)
                {
                    const size_t comma = s.find(',', start);
                    std::string part = s.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                    while (!part.empty() && part.front() == ' ')
                        part.erase(part.begin());
                    while (!part.empty() && part.back() == ' ')
                        part.pop_back();
                    names.push_back(part);
                    if (comma == std::string::npos)
                        break;
                    start = comma + 1;
                }
            }
            const std::string by = a.get<std::string>("by", "selection");
            if (by == "selection")
            {
                UndoChunk chunk("Split Pieces");
                return fromSelection(g, names.size() > 1 ? names[1] : std::string(), nullptr, names.size() > 0 ? names[0] : std::string(), "splitPieces");
            }
            if (by != "height" && by != "plane")
                throw CommandError("splitPieces: by is selection, height or plane");
            std::vector<NodeId> meshes;
            for (const std::string& name : meshObjects(a, "splitPieces"))
                meshes.push_back(instancing::root(g, g.find(name)->id()));
            if (by == "plane" && a.has("planes"))
            {
                const std::vector<split::Plane> planes = split::planesFromJson(g, a.flags["planes"]);
                if (planes.empty())
                    throw CommandError("splitPieces: planes is empty");
                UndoChunk chunk("Split Pieces");
                json out = json::array();
                for (NodeId id : meshes)
                    out.push_back(splitMeshByDiscs(g, id, planes, std::max(0.0, a.get<double>("tolerance", 0.01)), names));
                return out;
            }
            const glm::dvec3 up = math::axisBasis().up;
            const glm::dvec3 normal = by == "height" ? up : rigutil::vec3Of(a.flags.value("normal", json::array({0.0, 1.0, 0.0})));
            if (glm::length(normal) < 1e-9)
                throw CommandError("splitPieces: normal has no length");
            const glm::dvec3 origin = by == "height" ? up * a.get<double>("height", 0.0)
                                                     : rigutil::vec3Of(a.flags.value("origin", json::array({0.0, 0.0, 0.0})));
            UndoChunk chunk("Split Pieces");
            json out = json::array();
            for (NodeId id : meshes)
                out.push_back(splitMesh(g, id, origin, glm::normalize(normal), std::max(0.0, a.get<double>("tolerance", 0.01)), names));
            return out;
        },
    });

    ops::options::Override o;
    o.order = {"by", "height", "origin", "normal", "names", "tolerance"};
    o.hidden = {"planes"};
    o.editors["by"] = "segmented";
    o.choices["by"] = {{"selection", "Selection"}, {"height", "Height"}, {"plane", "Plane"}};
    o.enabledWhen["height"] = {"by", {"height"}};
    o.enabledWhen["origin"] = {"by", {"plane"}};
    o.enabledWhen["normal"] = {"by", {"plane"}};
    o.enabledWhen["tolerance"] = {"by", {"height", "plane"}};
    o.fills.push_back({"From Selection", "Set the height and origin to the selected components' centre.", [] {
                           const glm::dvec3 c = selectionCenter();
                           const glm::dvec3 up = math::axisBasis().up;
                           return json{{"height", glm::dot(c, up)}, {"origin", json::array({c.x, c.y, c.z})}};
                       }});
    o.docs = "pieces";
    ops::options::setOverride("splitPieces", std::move(o));

    ops::registerCommand({
        .name = "piecesFromSelection",
        .doc = "Make the selected faces a piece of their own, such as a character's head, or move them into an existing piece. The mesh "
               "keeps one modifier stack, so the pieces shade as one where they meet. Split Pieces does the same with by=selection. "
               "Returns the piece per mesh.",
        .flags = {{"name", "n", T::String, nullptr, "The new piece's name. Default: Top."},
                  {"piece", "p", T::Any, nullptr, "An existing piece (name or id) to move the faces into instead."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            g.evaluate();
            UndoChunk chunk("Pieces from Selection");
            const json piece = a.has("piece") ? a.flags["piece"] : json();
            return fromSelection(g, a.get<std::string>("name", ""), a.has("piece") ? &piece : nullptr, "", "piecesFromSelection");
        },
    });

    ops::registerCommand({
        .name = "combineAsPieces",
        .doc = "Join meshes that were split by hand (a door's halves, a head and a body) into one mesh with a piece per source, so they "
               "share one modifier stack and shade as one across the seam. Points that touch are welded, and faces closing a seam inside "
               "the other mesh are removed and turned into that piece's cap. Skin weights and morph targets are merged, and the first "
               "mesh's stack is kept. Returns what was welded and capped.",
        .positionalDoc = "meshes",
        .flags = {{"tolerance", "t", T::Float, 0.01, "Points this close weld, cm.", {}, {}, 0.0}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            std::vector<NodeId> meshes;
            for (const std::string& name : meshObjects(a, "combineAsPieces"))
            {
                const NodeId id = g.find(name)->id();
                if (instancing::root(g, id) != id)
                    throw CommandError("combineAsPieces: " + name + " is an instance. Make it unique first");
                meshes.push_back(id);
            }
            if (meshes.size() < 2)
                throw CommandError("combineAsPieces: select at least two meshes");
            UndoChunk chunk("Combine as Pieces");
            return combine(g, meshes, std::max(1e-6, a.get<double>("tolerance")));
        },
    });


    ops::registerCommand({
        .name = "splitPlane",
        .doc = "Make a split plane: an object whose +Y side splits the meshes assigned to it into a piece of their own, live, as a "
               "top-down game hides the upper half of walls and doors. Move or turn it and the meshes split again. The selected meshes "
               "are assigned to it. Returns its name.",
        .positionalDoc = "meshes",
        .flags = {{"name", "n", T::String, "SplitPlane", "The plane's name."},
                  {"height", "h", T::Float, nullptr, "World height along the scene's up axis, cm. Default: the middle of the meshes."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            g.evaluate();
            std::vector<NodeId> meshes;
            for (const std::string& name : withGroupMeshes(a.objects()))
                if (Node* n = g.find(name); n && n->type().isA("mesh"))
                    meshes.push_back(instancing::root(g, n->id()));
            const math::AxisBasis& basis = math::axisBasis();
            geo::Bounds b;
            for (NodeId id : meshes)
                if (MeshPtr cage = modifiers::cage(g, id))
                {
                    const glm::dmat4 w = g.node(id)->as<glm::dmat4>(Transform::kWorldMatrix);
                    const geo::Bounds lb = cage->bounds();
                    if (lb.valid())
                        for (int k = 0; k < 8; ++k)
                            b.extend(glm::dvec3(w * glm::dvec4(k & 1 ? lb.max.x : lb.min.x, k & 2 ? lb.max.y : lb.min.y, k & 4 ? lb.max.z : lb.min.z, 1.0)));
                }
            glm::dvec3 at = b.valid() ? b.center() : glm::dvec3(0.0);
            if (a.has("height"))
                at = at - basis.up * glm::dot(at, basis.up) + basis.up * a.get<double>("height");
            UndoChunk chunk("Split Plane");
            Node* p = g.createNode(*types::find("splitPlane"), a.get<std::string>("name", "SplitPlane"), kNoNode, true);
            g.setValue({p->id(), Transform::kTranslate, -1}, at);
            if (basis.up.z > 0.5)
                g.setValue({p->id(), Transform::kRotate, -1}, glm::dvec3(90.0, 0.0, 0.0));
            if (b.valid())
            {
                // Square, over the meshes' footprint, so it reads as a plane from any side.
                const glm::dvec3 size = b.size();
                const double across = std::max({size.x, basis.up.z > 0.5 ? size.y : size.z, 100.0}) * 1.2;
                g.setValue({p->id(), kWidth, -1}, across);
                g.setValue({p->id(), kLength, -1}, across);
            }
            for (NodeId id : meshes)
                assignPlane(g, p->id(), id);
            g.select({p->id()});
            return p->path();
        },
    });

    ops::registerCommand({
        .name = "assignSplitPlane",
        .doc = "Assign meshes to a split plane, so its +Y side becomes a piece of each, live. Name the plane first, or select it with the "
               "meshes. With remove, the meshes stop following it and their faces go back to the pieces they had.",
        .positionalDoc = "plane, then meshes",
        .flags = {{"remove", "r", T::Bool, false, "Unassign the meshes instead."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            g.evaluate();
            NodeId plane = kNoNode;
            std::vector<NodeId> meshes;
            for (const std::string& name : a.objects())
            {
                Node* n = g.find(name);
                if (!n)
                    continue;
                if (n->type().isA("splitPlane") && plane == kNoNode)
                    plane = n->id();
                else if (n->type().isA("mesh"))
                    meshes.push_back(instancing::root(g, n->id()));
                else if (pieces::isPieces(*n))
                    if (const NodeId m = modifiers::meshOf(g, n->id()); m != kNoNode)
                        meshes.push_back(m);
            }
            const bool remove = a.get<bool>("remove", false);
            if (plane == kNoNode && !remove)
                throw CommandError("assignSplitPlane: select a split plane and the meshes it cuts");
            if (meshes.empty())
                throw CommandError("assignSplitPlane: select the meshes to assign");
            UndoChunk chunk(remove ? "Unassign Split Plane" : "Assign Split Plane");
            json out = json::array();
            for (NodeId id : meshes)
            {
                if (remove)
                {
                    const NodeId mod = find(g, id);
                    if (mod == kNoNode || !g.source({mod, kPlaneMatrix, -1}))
                        continue;
                    if (plane != kNoNode && g.source({mod, kPlaneMatrix, -1})->node != plane)
                        continue;
                    for (int attr : {kPlaneMatrix, kPlaneWidth, kPlaneLength, kPlaneUnbound})
                        if (g.source({mod, attr, -1}))
                            g.disconnect({mod, attr, -1});
                }
                else
                    assignPlane(g, plane, id);
                out.push_back(g.node(id)->path());
            }
            return out;
        },
    });


    ops::registerCommand({
        .name = "addPieceModifier",
        .doc = "Add a modifier that works on one piece, or only its cap, such as an extrude raising a pillar's top or a bevel on a door's "
               "cut edge. It goes above Pieces, where the pieces and caps exist, so the split stays live. Returns the modifier.",
        .positionalDoc = "mesh",
        .flags = {{"kind", "k", T::String, "extrude", "The modifier kind, as addModifier takes it (extrude, bevel, subdivision...)."},
                  {"piece", "p", T::Any, 0, "The piece, by name or id."},
                  {"faces", "f", T::String, "cap", "cap: only the faces the piece's cap made. wholePiece: every face of the piece.", {"cap", "wholePiece"}}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const std::vector<std::string> objs = a.objects();
            if (objs.empty())
                throw CommandError("addPieceModifier: name a mesh");
            const NodeId mesh = meshOfArg(g, objs.back(), "addPieceModifier");
            const NodeId mod = find(g, mesh);
            if (mod == kNoNode)
                throw CommandError("addPieceModifier: " + g.node(mesh)->name() + " has no pieces");
            std::vector<PieceInfo> t = table(g, mod);
            const int piece = pieceArg(t, a.flags.value("piece", json(0)), "addPieceModifier");
            if (piece < 0 || size_t(piece) >= t.size())
                throw CommandError(std::format("addPieceModifier: no piece {}", piece));
            const std::string faces = a.get<std::string>("faces", "cap");
            if (faces != "cap" && faces != "wholePiece")
                throw CommandError("addPieceModifier: faces is cap or wholePiece");
            if (faces == "cap" && !t[size_t(piece)].cap)
                throw CommandError("addPieceModifier: " + t[size_t(piece)].name + " has no cap. Turn its Cap on first.");
            UndoChunk chunk("Add Piece Modifier");
            const NodeId added = modifiers::add(g, mesh, a.get<std::string>("kind", "extrude"), json::object());
            Node& n = *g.node(added);
            if (n.type().attrIndex("piece") < 0)
                throw CommandError("addPieceModifier: a " + n.type().name + " can't work on one piece");
            // New modifiers go under Pieces: this one belongs above it.
            ops::execute("moveModifier", {{"args", {n.path()}}, {"by", 1}});
            g.setValue({added, n.type().attrIndex("piece"), -1}, int64_t(piece));
            g.setValue({added, n.type().attrIndex("pieceFaces"), -1}, int64_t(faces == "cap" ? 1 : 0));
            // What was selected when it was added belongs to another mesh shape: it works on the whole of its piece or cap.
            if (const int c = n.type().attrIndex("components"); c >= 0)
                g.setValue({added, c, -1}, DataPtr());
            return n.path();
        },
    });

    ops::registerCommand({
        .name = "editPiece",
        .doc = "Change one piece of a mesh: its name, whether its seam border is capped, whether it takes the mesh's collision, and "
               "whether the viewport hides it to preview the game hiding it.",
        .positionalDoc = "mesh or piecesModifier",
        .flags = {{"piece", "p", T::Any, 0, "The piece, by name or id."},
                  {"name", "n", T::String, nullptr, "New name."},
                  {"cap", "", T::Bool, nullptr, "Close its border along seams with a face."},
                  {"capInset", "", T::Float, nullptr, "Inset the cap from its border, cm. With capHeight it makes a raised or sunk panel."},
                  {"capHeight", "", T::Float, nullptr, "Raise the cap along its normal, cm. Negative sinks it."},
                  {"capSides", "", T::String, nullptr,
                   "Where the inset applies. long: only along the two long sides of a wall, so the raised panel runs out flush through both "
                   "ends and the piece across the seam is notched to fit over it.",
                   {"all", "long"}},
                  {"collision", "", T::Bool, nullptr, "Give it the mesh's simple collision on export."},
                  {"hidden", "", T::Bool, nullptr, "Hide it in the viewport. Exports keep it."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const std::vector<std::string> objs = a.objects();
            if (objs.empty())
                throw CommandError("editPiece: name a mesh");
            const NodeId mesh = meshOfArg(g, objs.back(), "editPiece");
            const NodeId mod = find(g, mesh);
            if (mod == kNoNode)
                throw CommandError("editPiece: " + g.node(mesh)->name() + " has no pieces");
            MeshPtr cage = modifiers::cage(g, mesh);
            std::vector<PieceInfo> t = table(g, mod, cage ? geo::pieces::faceCounts(*cage).size() : 0);
            const int id = pieceArg(t, a.flags["piece"], "editPiece");
            if (id < 0 || size_t(id) >= t.size())
                throw CommandError(std::format("editPiece: no piece {}", id));
            PieceInfo& p = t[size_t(id)];
            if (a.has("name"))
            {
                const std::string name = a.get<std::string>("name");
                if (name.empty())
                    throw CommandError("editPiece: a piece needs a name");
                p.name = uniqueName(t, name, id);
            }
            if (a.has("cap"))
                p.cap = a.get<bool>("cap");
            if (a.has("capInset"))
                p.capInset = a.get<double>("capInset");
            if (a.has("capHeight"))
                p.capHeight = a.get<double>("capHeight");
            if (a.has("capSides"))
                p.capLongSides = a.get<std::string>("capSides") == "long";
            if (a.has("collision"))
                p.collision = a.get<bool>("collision");
            if (a.has("hidden"))
                p.hidden = a.get<bool>("hidden");
            storeTable(g, mod, std::move(t));
            return describe(g, mesh);
        },
    });

    ops::registerCommand({
        .name = "pieces",
        .doc = "A mesh's pieces: {mesh, modifier, layout, plane, pieces: [{id, name, faces, cap, capInset, capHeight, capSides, capSidesFailed, collision, hidden}], "
               "seamEdges}.",
        .positionalDoc = "mesh or piecesModifier",
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const std::vector<std::string> objs = a.objects();
            if (objs.empty())
                throw CommandError("pieces: name a mesh");
            return describe(g, meshOfArg(g, objs.back(), "pieces"));
        },
    });
}
} // namespace pieces
} // namespace lila::scene
