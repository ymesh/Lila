#include "scene/ExtrudeModifier.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "geo/Mesh.h"
#include "geo/Ops.h"
#include "geo/PickFollower.h"
#include "geo/Pieces.h"
#include "geo/Symmetry.h"
#include "scene/AttrBuilders.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/Pieces.h"

#include <algorithm>
#include <unordered_map>

namespace lila::scene
{
using namespace attrdefs;

namespace
{
using geo::Index;

class ExtrudeModifierNode final : public ModifierNode
{
public:
    enum Attr
    {
        kInMesh,
        kEnabled,
        kExportEnabled,
        kThickness,
        kOffset,
        kIndividual,
        kKeepBack,
        kComponents,
        kMeshMatrix,
        kOutMesh,
        kLost,
    };

    ExtrudeModifierNode();

    void compute(const EvalContext& ctx) override;
};

/** Finds faces again by their centre, on a hash grid of cells a few tolerances wide. */
class CentreMatcher
{
public:
    explicit CentreMatcher(const geo::Mesh& m) : mMesh(m)
    {
        mTolerance = std::max(1e-6, glm::length(m.bounds().size()) * 1e-6);
        mCell = mTolerance * 4.0;
        for (Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f))
                mGrid[key(cellOf(m.faceCentroid(f)))].push_back(f);
    }

    Index find(const glm::dvec3& centre) const
    {
        const glm::ivec3 c = cellOf(centre);
        Index best = geo::kInvalid;
        double bestDistance = mTolerance;
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz)
                    if (auto it = mGrid.find(key(c + glm::ivec3(dx, dy, dz))); it != mGrid.end())
                        for (Index f : it->second)
                            if (double d = glm::length(mMesh.faceCentroid(f) - centre); d <= bestDistance)
                            {
                                best = f;
                                bestDistance = d;
                            }
        return best;
    }

private:
    glm::ivec3 cellOf(const glm::dvec3& p) const { return glm::ivec3(glm::floor(p / mCell)); }
    static uint64_t key(const glm::ivec3& c)
    {
        return (uint64_t(uint32_t(c.x)) * 73856093ull) ^ (uint64_t(uint32_t(c.y)) * 19349663ull) ^ (uint64_t(uint32_t(c.z)) * 83492791ull);
    }

    const geo::Mesh& mMesh;
    double mTolerance = 1e-6;
    double mCell = 4e-6;
    std::unordered_map<uint64_t, std::vector<Index>> mGrid;
};

bool componentsMatch(const geo::Mesh& m, const ExtrudeComponents& c)
{
    return m.pointCapacity() == c.pointCount && m.edgeCapacity() == c.edgeCount && m.faceCapacity() == c.faceCount;
}

extrudeModifier::Resolved resolveOn(const geo::Mesh& m, const Node& n)
{
    return extrudeModifier::resolveComponents(m, extrudeModifier::storedComponents(n), n.id());
}
} // namespace

namespace
{
constexpr std::string_view kMarkPrefix = "lila:picked:";

std::string markLayer(NodeId modifier) { return std::string(kMarkPrefix) + std::to_string(modifier); }

/** Per stored component the face or edge of m it is, or kInvalid. exact is false when any is missing or only part of an edge. */
std::vector<Index> findEach(const geo::Mesh& m, const ExtrudeComponents& c, bool& exact)
{
    const bool same = componentsMatch(m, c);
    std::vector<Index> out;
    exact = true;
    if (c.edges)
    {
        geo::EdgeMatcher matcher(m);
        for (const geo::EdgeRef& ref : c.edgeRefs)
        {
            geo::EdgeMatch how = geo::EdgeMatch::Lost;
            out.push_back(matcher.find(ref, same, &how));
            exact &= how == geo::EdgeMatch::Id || how == geo::EdgeMatch::Position;
        }
        return out;
    }
    std::optional<CentreMatcher> matcher;
    for (const ExtrudeComponents::FaceRef& ref : c.faces)
    {
        Index f = same && ref.face < m.faceCapacity() && m.faceValid(ref.face) ? ref.face : geo::kInvalid;
        if (f == geo::kInvalid)
        {
            if (!matcher)
                matcher.emplace(m);
            f = matcher->find(ref.centre);
        }
        out.push_back(f);
        exact &= f != geo::kInvalid;
    }
    return out;
}

/** Per stored component one face or edge of m marked as it, or kInvalid. Empty when m holds no marks of the modifier. */
std::vector<Index> markedEach(const geo::Mesh& m, const ExtrudeComponents& c, NodeId modifier)
{
    const std::span<const int32_t> marks = (c.edges ? m.edgeAttrs() : m.faceAttrs()).get<int32_t>(markLayer(modifier));
    std::vector<Index> out(c.edges ? c.edgeRefs.size() : c.faces.size(), geo::kInvalid);
    bool any = false;
    for (Index i = 0; i < Index(marks.size()); ++i)
        if (marks[i] > 0 && size_t(marks[i]) <= out.size() && (c.edges ? m.edgeValid(i) : m.faceValid(i)))
        {
            out[size_t(marks[i]) - 1] = i;
            any = true;
        }
    return any ? out : std::vector<Index>();
}

void removeMarks(geo::AttributeSet& attrs)
{
    for (const std::string& name : attrs.names())
        if (name.starts_with(kMarkPrefix))
            attrs.remove(name);
}

bool hasMarks(const geo::AttributeSet& attrs)
{
    for (size_t i = 0; i < attrs.layerCount(); ++i)
        if (std::string_view(attrs.layer(i).name()).starts_with(kMarkPrefix))
            return true;
    return false;
}
} // namespace

const ExtrudeComponents* extrudeModifier::storedComponents(const Node& modifier)
{
    const int attr = modifier.type().attrIndex("components");
    if (attr < 0 || modifier.type().attrs[size_t(attr)].type != PlugType::Data)
        return nullptr;
    return dynamic_cast<const ExtrudeComponents*>(modifier.as<DataPtr>(attr).get());
}

void extrudeModifier::markComponents(geo::Mesh& m, const Node& modifier)
{
    LILA_ZONE();

    const ExtrudeComponents* c = storedComponents(modifier);
    if (!c)
        return;
    bool exact = true;
    const std::vector<Index> ids = findEach(m, *c, exact);
    // The component's number plus one: 0 is what unmarked and newly made faces hold.
    std::span<int32_t> marks = (c->edges ? m.edgeAttrs() : m.faceAttrs()).getOrAdd<int32_t>(markLayer(modifier.id()));
    for (size_t i = 0; i < ids.size(); ++i)
        if (ids[i] != geo::kInvalid)
            marks[ids[i]] = int32_t(i) + 1;
}

bool extrudeModifier::allFound(const geo::Mesh& m, const ExtrudeComponents& c)
{
    bool exact = true;
    findEach(m, c, exact);
    return exact;
}

bool extrudeModifier::hasMarks(const geo::Mesh& m, NodeId modifier)
{
    const std::string layer = markLayer(modifier);
    return m.faceAttrs().has(layer) || m.edgeAttrs().has(layer);
}

bool extrudeModifier::hasMarks(const geo::Mesh& m) { return scene::hasMarks(m.faceAttrs()) || scene::hasMarks(m.edgeAttrs()); }

void extrudeModifier::removeMarks(geo::Mesh& m)
{
    scene::removeMarks(m.faceAttrs());
    scene::removeMarks(m.edgeAttrs());
}

extrudeModifier::Resolved extrudeModifier::resolveComponents(const geo::Mesh& m, const ExtrudeComponents* c, NodeId modifier)
{
    LILA_ZONE();

    extrudeModifier::Resolved r;
    if (!c)
    {
        for (Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f))
                r.ids.push_back(f);
        return r;
    }
    r.kind = c->edges ? ComponentMode::Edge : ComponentMode::Face;
    bool exact = true;
    const std::vector<Index> found = findEach(m, *c, exact);
    if (!exact && modifier != kNoNode)
    {
        const std::span<const int32_t> marks = (c->edges ? m.edgeAttrs() : m.faceAttrs()).get<int32_t>(markLayer(modifier));
        std::vector<char> seen(found.size(), 0);
        for (Index i = 0; i < Index(marks.size()); ++i)
            if (marks[i] > 0 && size_t(marks[i]) <= seen.size() && (c->edges ? m.edgeValid(i) : m.faceValid(i)))
            {
                r.ids.push_back(i);
                seen[size_t(marks[i]) - 1] = 1;
            }
        if (!r.ids.empty())
        {
            r.lost = int(std::ranges::count(seen, 0));
            return r;
        }
    }
    for (Index id : found)
        if (id != geo::kInvalid)
            r.ids.push_back(id);
        else
            ++r.lost;
    std::sort(r.ids.begin(), r.ids.end());
    r.ids.erase(std::unique(r.ids.begin(), r.ids.end()), r.ids.end());
    return r;
}

namespace
{
/** The extrusion of in, as the modifier's settings ask; lost counts stored components no longer found. */
static geo::Mesh extrudeRun(const geo::Mesh& in, const Node& n, int* lost)
{
    using A = ExtrudeModifierNode;
    extrudeModifier::Resolved r = resolveOn(in, n);
    if (lost)
        *lost = r.lost;
    if (r.ids.empty())
        return in;
    geo::Mesh m = in;
    // On a cap the base is the piece's rim, which the cap joins back to: a face closing it would sit inside.
    const int scope = n.type().attrIndex("pieceFaces");
    const bool keepBack = n.as<bool>(A::kKeepBack) && !(scope >= 0 && n.as<int64_t>(scope) == 1);
    if (r.kind == ComponentMode::Edge)
        geo::extrudeEdges(m, r.ids, geo::EdgeExtrudeOptions{n.as<double>(A::kThickness), n.as<double>(A::kOffset), nullptr});
    else if (const double inset = n.as<double>(A::kOffset); !keepBack && r.ids.size() == 1 && inset > 0.0)
    {
        // A single cap face: a true polygon inset, clean on bevelled corners, then a straight extrude.
        if (const Index inner = geo::pieces::insetFace(m, r.ids[0], inset); inner != geo::kInvalid)
            geo::extrudeFaces(m, std::vector<Index>{inner}, geo::ExtrudeOptions{n.as<double>(A::kThickness), false, nullptr, 0.0, false});
    }
    else
    {
        const geo::ExtrudeResult made =
            geo::extrudeFaces(m, r.ids, geo::ExtrudeOptions{n.as<double>(A::kThickness), n.as<bool>(A::kIndividual), nullptr, n.as<double>(A::kOffset),
                                                            keepBack, glm::dmat3(n.as<glm::dmat4>(A::kMeshMatrix))});
        // New faces copy the attributes of the face beside them, marks for later modifiers included, which are the cap's alone.
        for (const std::string& layer : m.faceAttrs().names())
            if (layer.starts_with(kMarkPrefix))
                if (std::span<int32_t> marks = m.faceAttrs().get<int32_t>(layer); !marks.empty())
                    for (const std::vector<Index>* ids : {&made.sides, &made.back})
                        for (Index f : *ids)
                            marks[f] = 0;
    }
    m.compact();
    return m;
}

ExtrudeModifierNode::ExtrudeModifierNode()
{
    inAttr = kInMesh;
    enabledAttr = kEnabled;
    outAttr = kOutMesh;
    // Exports re-run it from here; the viewport's compute does the same and also reports lost components.
    apply = [](const geo::Mesh& in, const Node& n) { return extrudeRun(in, n, nullptr); };
}

void ExtrudeModifierNode::compute(const EvalContext&)
{
    LILA_ZONE();

    mError.clear();
    const MeshPtr& in = as<MeshPtr>(kInMesh);
    setOutput(kOutMesh, in);
    setOutput(kLost, int64_t(0));
    if (!in || !as<bool>(kEnabled) || modifiers::bypassed(in))
        return;
    try
    {
        int lost = 0;
        geo::Mesh m = pieces::scoped(*modifiers::markedInput(*this, in), *this, [&](const geo::Mesh& part) { return extrudeRun(part, *this, &lost); });
        setOutput(kLost, int64_t(lost));
        setOutput(kOutMesh, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
    }
    catch (const std::exception& e)
    {
        log::warn("{}: {}", name(), e.what());
        mError = e.what();
        setOutput(kOutMesh, in);
    }
}

json edgeRefToJson(const geo::EdgeRef& r)
{
    return json::array({r.edge, r.p0, r.p1, r.a.x, r.a.y, r.a.z, r.b.x, r.b.y, r.b.z});
}

geo::EdgeRef edgeRefFromJson(const json& j)
{
    geo::EdgeRef r;
    if (!j.is_array() || j.size() != 9)
        return r;
    r.edge = j[0].get<Index>();
    r.p0 = j[1].get<Index>();
    r.p1 = j[2].get<Index>();
    r.a = {j[3].get<double>(), j[4].get<double>(), j[5].get<double>()};
    r.b = {j[6].get<double>(), j[7].get<double>(), j[8].get<double>()};
    return r;
}

/** addModifier's hook: the new modifier takes the mesh's selected faces, or edges in edge mode, with their mirror images under symmetry. */
void takeSelection(Graph& g, Node& mod, NodeId mesh)
{
    if (DataPtr c = extrudeModifier::selectedComponents(g, mesh))
        g.setValue({mod.id(), ExtrudeModifierNode::kComponents, -1}, c);
    if (Node* n = g.node(mesh))
        g.setValue({mod.id(), ExtrudeModifierNode::kMeshMatrix, -1}, n->as<glm::dmat4>(Transform::kWorldMatrix));
}
} // namespace

DataPtr extrudeModifier::selectedComponents(Graph& g, NodeId mesh)
{
    const ComponentMode mode = components::mode();
    if (mode == ComponentMode::Object)
        return nullptr;
    const components::Ids& sel = components::selected(mesh, mode);
    MeshPtr cage = sel.empty() ? nullptr : modifiers::cage(g, mesh);
    if (!cage)
        return nullptr;
    const bool edges = mode == ComponentMode::Edge;
    std::vector<Index> ids = components::convert(*cage, mode, sel, edges ? ComponentMode::Edge : ComponentMode::Face);
    Node& n = *g.node(mesh);
    if (const int64_t axis = n.as<int64_t>(MeshNode::kSymmetry); axis >= 1 && axis <= 3)
    {
        geo::Mesh copy = *cage;
        const double tolerance = std::max(1e-4, glm::length(copy.bounds().size()) * 1e-5);
        geo::SymmetryMap map = geo::SymmetryMap::persistent(copy, int(axis - 1), tolerance, nullptr, symmetryOffset(n, int(axis - 1)));
        ids = edges ? map.expandEdges(copy, ids) : map.expandFaces(copy, ids);
    }
    return ExtrudeComponents::take(*cage, edges, ids);
}

json ExtrudeComponents::toJson() const
{
    json f = json::array(), e = json::array();
    for (const FaceRef& r : faces)
        f.push_back(json::array({r.face, r.centre.x, r.centre.y, r.centre.z}));
    for (const geo::EdgeRef& r : edgeRefs)
        e.push_back(edgeRefToJson(r));
    return {{"kind", kind()},       {"edges", edges}, {"points", pointCount}, {"edgeCount", edgeCount},
            {"faceCount", faceCount}, {"faces", f},     {"edgeRefs", e}};
}

DataPtr ExtrudeComponents::fromJson(const json& j)
{
    auto c = std::make_shared<ExtrudeComponents>();
    c->edges = j.value("edges", false);
    c->pointCount = j.value("points", Index(0));
    c->edgeCount = j.value("edgeCount", Index(0));
    c->faceCount = j.value("faceCount", Index(0));
    for (const json& r : j.value("faces", json::array()))
        if (r.is_array() && r.size() == 4)
            c->faces.push_back({r[0].get<Index>(), {r[1].get<double>(), r[2].get<double>(), r[3].get<double>()}});
    for (const json& r : j.value("edgeRefs", json::array()))
        c->edgeRefs.push_back(edgeRefFromJson(r));
    return c;
}

std::shared_ptr<ExtrudeComponents> ExtrudeComponents::take(const geo::Mesh& mesh, bool edges, const std::vector<Index>& ids)
{
    auto c = std::make_shared<ExtrudeComponents>();
    c->edges = edges;
    c->pointCount = mesh.pointCapacity();
    c->edgeCount = mesh.edgeCapacity();
    c->faceCount = mesh.faceCapacity();
    for (Index id : ids)
        if (edges && id < mesh.edgeCapacity() && mesh.edgeValid(id))
            c->edgeRefs.push_back(geo::edgeRef(mesh, id));
        else if (!edges && id < mesh.faceCapacity() && mesh.faceValid(id))
            c->faces.push_back({id, mesh.faceCentroid(id)});
    return c;
}

namespace extrudeModifier
{
bool isExtrude(const Node& n) { return dynamic_cast<const ExtrudeModifierNode*>(&n) != nullptr; }

std::optional<Resolved> resolve(Graph& g, NodeId modifier)
{
    Node* n = g.node(modifier);
    if (!n || !isExtrude(*n))
        return std::nullopt;
    g.evaluate();
    MeshPtr in = n->as<MeshPtr>(ExtrudeModifierNode::kInMesh);
    if (!in)
        return std::nullopt;
    Resolved r = resolveOn(*in, *n);
    r.input = in;
    return r;
}

void baseRemapped(Graph& g, Node& modifier, const geo::PickMap& follow, const geo::Mesh& before, const geo::Mesh& base)
{
    if (!isExtrude(modifier))
        return;
    if (DataPtr next = followComponents(storedComponents(modifier), follow, before, base))
        g.setValue({modifier.id(), ExtrudeModifierNode::kComponents, -1}, next);
}

int dropLost(Graph& g, Node& modifier)
{
    const ExtrudeComponents* c = storedComponents(modifier);
    const MeshPtr in = static_cast<ModifierNode&>(modifier).as<MeshPtr>(static_cast<ModifierNode&>(modifier).inAttr);
    if (!c || !in)
        return 0;
    bool exact = true;
    std::vector<Index> found = findEach(*in, *c, exact);
    // Marks stand in as a whole when any is missing, as in resolveComponents.
    if (const std::vector<Index> marked = exact ? std::vector<Index>() : markedEach(*in, *c, modifier.id()); !marked.empty())
        found = marked;
    auto next = std::make_shared<ExtrudeComponents>(*c);
    auto keep = [&](auto& refs) {
        size_t i = 0;
        return std::erase_if(refs, [&](const auto&) { return found[i++] == geo::kInvalid; });
    };
    const size_t dropped = c->edges ? keep(next->edgeRefs) : keep(next->faces);
    if (dropped > 0)
        g.setValue({modifier.id(), modifier.type().attrIndex("components"), -1}, DataPtr(next));
    return int(dropped);
}

DataPtr transformComponents(const ExtrudeComponents* c, const glm::dmat4& m)
{
    if (!c)
        return nullptr;
    auto next = std::make_shared<ExtrudeComponents>(*c);
    for (ExtrudeComponents::FaceRef& r : next->faces)
        r.centre = glm::dvec3(m * glm::dvec4(r.centre, 1.0));
    for (geo::EdgeRef& r : next->edgeRefs)
        geo::transformRef(r, m);
    return next;
}

void baseTransformed(Graph& g, Node& modifier, const glm::dmat4& m)
{
    if (!isExtrude(modifier))
        return;
    if (DataPtr next = transformComponents(dynamic_cast<const ExtrudeComponents*>(modifier.as<DataPtr>(ExtrudeModifierNode::kComponents).get()), m))
        g.setValue({modifier.id(), ExtrudeModifierNode::kComponents, -1}, next);
}

DataPtr followComponents(const ExtrudeComponents* c, const geo::PickMap& follow, const geo::Mesh& before, const geo::Mesh& base)
{
    if (!c)
        return nullptr;
    bool exact = true;
    const std::vector<Index> found = findEach(before, *c, exact);
    std::vector<Index> ids;
    ExtrudeComponents unknown;
    for (size_t i = 0; i < found.size(); ++i)
        if (const auto now = c->edges ? follow.edge(found[i]) : follow.face(found[i]))
            std::ranges::copy(*now, std::back_inserter(ids));
        else if (c->edges)
        {
            unknown.edgeRefs.push_back(c->edgeRefs[i]);
            unknown.edgeRefs.back().edge = unknown.edgeRefs.back().p0 = unknown.edgeRefs.back().p1 = geo::kInvalid;
        }
        else
            unknown.faces.push_back({geo::kInvalid, c->faces[i].centre});
    std::ranges::sort(ids);
    ids.erase(std::ranges::unique(ids).begin(), ids.end());
    auto next = ExtrudeComponents::take(base, c->edges, ids);
    std::ranges::copy(unknown.edgeRefs, std::back_inserter(next->edgeRefs));
    std::ranges::copy(unknown.faces, std::back_inserter(next->faces));
    return next;
}

void registerTypes()
{
    if (types::find("extrudeModifier"))
        return;
    data::registerKind("extrudeComponents", &ExtrudeComponents::fromJson);

    NodeType t;
    t.name = "extrudeModifier";
    t.icon = "stack-2";
    t.doc = "Extrudes faces, or grows strips off edges, as a live modifier. The faces or edges selected when it was added follow later "
            "edits under it, and you can still adjust its thickness and offset. Without a selection it extrudes every face.";
    t.ownAttrs = {
        {.name = "inMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrHidden},
        param("enabled", PlugType::Bool, true, "Turn the modifier off without removing it."),
        {.name = "exportEnabled", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrStorable,
         .doc = "Apply the modifier when exporting."},
        param("thickness", PlugType::Float, 10.0, "Distance along the normals, cm."),
        param("offset", PlugType::Float, 0.0,
              "For faces, inward distance of the extruded border, cm. Negative grows them. For edges, outward distance from their faces, cm."),
        param("individual", PlugType::Bool, false, "Extrude each face separately instead of connected faces as regions."),
        param("keepBack", PlugType::Bool, true, "Where the faces only border open edges, as a whole open shell, keep a copy facing back at the base."),
        {.name = "components", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "The faces or edges to extrude."},
        {.name = "meshMatrix", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "The mesh's world matrix when the modifier was added. Thickness and offset are world distances under it."},
        {.name = "outMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrOutput | AttrHidden},
        {.name = "lostComponents", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = AttrOutput,
         .doc = "Faces or edges no longer found on the input mesh."},
    };
    for (AttrDef& a : pieces::scopeAttrs())
        t.ownAttrs.push_back(std::move(a));
    t.create = [] { return std::make_unique<ExtrudeModifierNode>(); };
    types::registerType(std::move(t));
    modifiers::setCreateHook("extrudeModifier", takeSelection);
}
} // namespace extrudeModifier
} // namespace lila::scene
