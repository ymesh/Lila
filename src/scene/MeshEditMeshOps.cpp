#include "ops/Command.h"
#include "ops/Undo.h"
#include "core/Log.h"
#include "geo/Mesh.h"
#include "geo/Normals.h"
#include "geo/Ops.h"
#include "geo/Reduce.h"
#include "geo/Symmetry.h"
#include "geo/Topology.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/Isolation.h"
#include "scene/LastOp.h"
#include "scene/MeshEditInternal.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/ObjectSets.h"

#include <algorithm>
#include <format>
#include <iterator>
#include <map>
#include <set>

namespace lila::scene::detail
{
double mirrorPlaneOffset(const Node& n, const geo::Mesh& base, const std::string& space, int axis)
{
    if (space == "object")
        return n.as<glm::dvec3>(Transform::kRotatePivot)[axis];
    if (space == "boundingBox")
        if (const geo::Bounds b = base.bounds(); b.valid())
            return b.center()[axis];
    return 0.0;
}

namespace
{
Ids borderEdges(const geo::Mesh& m, const Ids& faces)
{
    std::vector<uint8_t> in(m.faceCapacity(), 0);
    for (Index f : faces)
        in[f] = 1;
    Ids out;
    for (Index e = 0; e < m.edgeCapacity(); ++e)
    {
        if (!m.edgeValid(e))
            continue;
        bool inside = false, outside = false;
        m.forEachEdgeCorner(e, [&](Index c) { (in[m.cornerFace(c)] ? inside : outside) = true; });
        if (inside && outside)
            out.push_back(e);
    }
    return out;
}

bool sameTopology(const geo::Mesh& a, const geo::Mesh& b)
{
    if (a.pointCapacity() != b.pointCapacity() || a.faceCapacity() != b.faceCapacity() || a.cornerCapacity() != b.cornerCapacity())
        return false;
    for (Index f = 0; f < a.faceCapacity(); ++f)
        if (a.faceValid(f) != b.faceValid(f) || (a.faceValid(f) && a.facePoints(f) != b.facePoints(f)))
            return false;
    return true;
}

/** The faces of each part the component selection cuts out of the mesh. Empty when it doesn't divide it. */
std::vector<Ids> partsOfSelection(const geo::Mesh& m, ComponentMode kind, const Ids& sel)
{
    std::vector<uint8_t> block(m.edgeCapacity(), 0);
    for (Index e : kind == ComponentMode::Face ? borderEdges(m, sel) : sel)
        block[e] = 1;
    std::vector<Index> part, shell;
    const Index partCount = geo::faceComponents(m, part, block);
    const Index shellCount = geo::faceComponents(m, shell);
    if (partCount < 2)
        return {};
    std::vector<uint8_t> take(partCount, 0);
    if (kind == ComponentMode::Face)
        for (Index f : sel)
            take[part[f]] = 1;
    else
    {
        std::vector<Index> shellOf(partCount), partsIn(shellCount, 0);
        for (Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f))
                shellOf[part[f]] = shell[f];
        for (Index s : shellOf)
            ++partsIn[s];
        for (Index p = 0; p < partCount; ++p)
            take[p] = partsIn[shellOf[p]] > 1;
    }
    std::vector<Ids> byPart(partCount);
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f) && take[part[f]])
            byPart[part[f]].push_back(f);
    std::erase_if(byPart, [](const Ids& f) { return f.empty(); });
    return byPart;
}

Node* addPart(Graph& g, const Node& source, geo::Mesh mesh)
{
    Node* part = g.createNode(source.type(), source.name(), g.parent(source.id()), false);
    for (int attr : {Transform::kTranslate, Transform::kRotate, Transform::kScale, Transform::kRotatePivot, Transform::kScalePivot,
                     Transform::kRotatePivotTranslate, Transform::kScalePivotTranslate, Transform::kRotateOrder})
        g.setValue({part->id(), attr, -1}, g.storedValue({source.id(), attr, -1}));
    g.setValue({part->id(), MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>(std::move(mesh))));
    return part;
}

/** Cuts the parts the component selection outlines into new objects. Faces outside them stay in the original object. */
json separateSelection(Graph& g, ComponentMode from, const std::map<NodeId, Ids>& selected)
{
    json out = json::array();
    std::vector<NodeId> made;
    std::vector<std::string> undivided;
    for (const auto& [node, ids] : selected)
    {
        Node& n = *g.node(node);
        const MeshPtr cage = modifiers::cage(g, node);
        const ComponentMode kind = from == ComponentMode::Vertex ? ComponentMode::Edge : from;
        geo::Mesh paired = *cage;
        const auto sym = symmetryFor(n, paired);
        const Ids sel = withMirror(*cage, sym ? &*sym : nullptr, components::convert(*cage, from, ids, kind), kind);
        const std::vector<Ids> parts = partsOfSelection(*cage, kind, sel);
        if (parts.empty())
        {
            undivided.push_back(n.name());
            continue;
        }
        const MeshPtr shown = n.as<MeshPtr>(MeshNode::kOutMesh);
        const bool asShown = shown && sameTopology(*cage, *shown);
        if (!asShown)
            log::warn("polySeparate: {} has modifiers that change its faces, so the new objects are cut from the mesh without its modifiers", n.path());
        Ids gone;
        const size_t first = made.size();
        for (const Ids& faces : parts)
        {
            Node* part = addPart(g, n, geo::extractFaces(asShown ? *shown : *cage, faces));
            made.push_back(part->id());
            out.push_back(part->path());
            gone.insert(gone.end(), faces.begin(), faces.end());
        }
        isolation::inherit(std::vector<NodeId>(made.begin() + std::ptrdiff_t(first), made.end()), {node});
        if (gone.size() == size_t(cage->numFaces()))
        {
            g.deleteNode(node);
            continue;
        }
        const PlugRef base = basePlug(n);
        geo::Mesh rest = baseMesh(base);
        const MeshPtr old = std::get<MeshPtr>(g.storedValue(base));
        geo::deleteFaces(rest, gone);
        geo::MeshRemap remap;
        rest.compact(&remap);
        auto edited = std::make_shared<geo::Mesh>(std::move(rest));
        g.setValue(base, MeshPtr(edited));
        modifiers::baseRemapped(g, node, remap, old, *edited);
        objectSets::meshRemapped(g, node, remap);
    }
    if (made.empty())
        throw CommandError("polySeparate: the selection doesn't divide the mesh. Use Split Edges to open it without dividing it");
    for (const std::string& name : undivided)
        log::warn("polySeparate: the selection doesn't divide {}, so it is unchanged", name);
    components::clear();
    components::setMode(ComponentMode::Object);
    g.select(made);
    return out;
}
} // namespace

void registerMeshEditMeshOpsCommands()
{
    using T = ArgType;
    using K = ComponentMode;

    ops::registerCommand({
        .name = "polyReduce",
        .doc = "Reduce the polygon count of whole meshes while keeping their shape, silhouette, UVs and normals. The result is "
               "triangles (or quads with quads=True). A mesh with modifiers gets a decimate modifier on top instead. Honours "
               "the mesh's symmetry: one half (or one radial wedge) is reduced and mirrored (or repeated).",
        .positionalDoc = "objects",
        .flags = {{"ratio", "", T::Float, 0.5, "Fraction of triangles to keep, 0 to 1.", {}, {}, 0.0, 1.0},
                  {"targetTriangles", "", T::Int, 0, "Triangles to keep. Above 0 it overrides ratio.", {}, {}, 0.0},
                  {"keepBorders", "", T::Bool, true, "Open borders don't move."},
                  {"keepHardEdges", "", T::Bool, true, "Hard edges stay intact, as UV seams and material borders always do. Off lets them collapse for a lower count."},
                  {"symmetry", "", T::String, "auto", "auto (the mesh's symmetry setting), off, x, y or z.", {"auto", "off", "x", "y", "z"}},
                  {"quads", "", T::Bool, false, "Join triangle pairs back into quads where they make good ones."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            std::vector<NodeId> nodes;
            for (const std::string& name : meshObjects(a, "polyReduce"))
                nodes.push_back(g.find(name)->id());
            const std::string sym = a.get<std::string>("symmetry", "auto");
            if (sym != "auto" && sym != "off" && sym != "x" && sym != "y" && sym != "z")
                throw CommandError("polyReduce: symmetry must be auto, off, x, y or z");
            geo::ReduceOptions o;
            o.ratio = std::clamp(a.get<double>("ratio"), 0.0, 1.0);
            o.targetTriangles = Index(std::max(0, a.get<int>("targetTriangles")));
            o.keepBorders = a.get<bool>("keepBorders");
            o.keepHardEdges = a.get<bool>("keepHardEdges");
            o.quads = a.get<bool>("quads");
            UndoChunk chunk("Reduce");
            json out = json::object();
            for (NodeId id : nodes)
            {
                Node& n = *g.node(id);
                const int axis = sym == "auto" ? symmetryAxis(n) : sym == "off" ? -1 : sym[0] - 'x';
                if (!modifiers::stack(g, id).empty())
                {
                    json params = {{"ratio", o.ratio}, {"targetTriangles", int64_t(o.targetTriangles)}, {"keepBorders", o.keepBorders},
                                   {"keepHardEdges", o.keepHardEdges}, {"symmetry", axis + 1}, {"quads", o.quads}};
                    out[n.path()] = ops::execute("addModifier", {{"args", {n.path()}}, {"kind", "decimate"}, {"params", params}});
                    continue;
                }
                PlugRef base = basePlug(n);
                geo::Mesh mesh = baseMesh(base);
                if (const auto spec = symmetrySpec(n); sym == "auto" && spec && spec->radial)
                {
                    // Radial: reduce one wedge with its seams held, then repeat it round the axis.
                    const double tol = symmetryTolerance(mesh);
                    geo::cutToWedge(mesh, *spec->radial, 0, tol);
                    mesh.compact();
                    geo::ReduceOptions wo = o;
                    wo.keepBorders = true;
                    wo.symmetryAxis = -1;
                    wo.targetTriangles = o.targetTriangles / Index(spec->radial->order());
                    geo::ReduceResult r = geo::reduceMesh(mesh, wo);
                    geo::symmetrizeRadialTopology(r.mesh, *spec->radial, 0, tol);
                    out[n.path()] = r.mesh.numFaces();
                    g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(r.mesh))));
                    continue;
                }
                o.symmetryAxis = axis;
                o.symmetryOffset = symmetryOffset(n, axis);
                o.symmetryTolerance = symmetryTolerance(mesh);
                geo::ReduceResult r = geo::reduceMesh(mesh, o);
                if (r.symmetryIgnored)
                    log::warn("polyReduce {}: faces straddle the symmetry plane, so it was reduced without symmetry", n.path());
                if (axis >= 0 && axis == symmetryAxis(n))
                {
                    geo::removeSymmetryLayers(r.mesh);
                    geo::SymmetryMap::persistent(r.mesh, axis, symmetryTolerance(r.mesh), nullptr, symmetryOffset(n, axis));
                }
                out[n.path()] = r.mesh.numFaces();
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(r.mesh))));
            }
            components::clear();
            return out;
        },
    });

    ops::registerCommand({
        .name = "polyQuadrangulate",
        .doc = "Join neighbouring triangles of the selected faces (the whole mesh in object mode) into quads with even edge flow. "
               "Hard edges, seams, uv borders and material borders stay. With symmetry on, the mirrored faces join the mirrored way.",
        .flags = {{"maxAngle", "", T::Float, 40.0, "Largest angle between the two triangles, degrees.", {}, {}, 0.0, 180.0}},
        .run = [](const Args& a) -> json {
            return editSelected("Quadrangulate", K::Face, [&](geo::Mesh& m, const Ids& sel, const geo::SymmetryMap* s) {
                geo::QuadrangulateOptions o;
                o.maxFaceAngle = a.get<double>("maxAngle");
                Ids all = withMirror(m, s, sel, K::Face);
                if (all.empty())
                    for (Index f = 0; f < m.faceCapacity(); ++f)
                        if (m.faceValid(f))
                            all.push_back(f);
                const Index before = m.numFaces();
                Ids made = geo::quadrangulateFaces(m, all, o, s);
                if (m.numFaces() == before)
                    log::warn("Quadrangulate: no triangles could be joined");
                return sel.empty() ? EditResult{} : faces(std::move(made));
            }, true);
        },
    });

    ops::registerCommand({
        .name = "polySubdivide",
        .doc = "Split the selected faces into quads, or subdivide whole meshes when objects are given or no faces are selected. "
               "Whole meshes are smoothed with Catmull-Clark (crease-aware) unless smoothMesh is off. Selected faces keep the shape of the surface unless smooth is on, and the faces "
               "beside them gain points along the shared edges.",
        .positionalDoc = "objects",
        .flags = {{"levels", "", T::Int, 1, "Subdivision levels.", {}, {}, 1.0, 5.0},
                  {"smooth", "", T::Bool, false, "Selected faces: round the surface inside the selection. Its border stays in place."},
                  {"wholeMesh", "", T::Bool, false, "Subdivide the whole mesh even when faces are selected."},
                  {"smoothMesh", "", T::Bool, true, "Whole meshes: round the surface. Off splits every face and keeps the mesh's shape, uvs and hard edges."},
                  {"keepHardEdges", "", T::Bool, false, "Keep normals split along hard edges. Off smooths the shading across them."},
                  {"uvs", "", T::String, "fitSurface", "Island interior uvs: fitSurface spreads them evenly over the smoothed surface. blend smooths them "
                                                       "like the points.",
                   {"fitSurface", "blend"}},
                  {"uvCorners", "", T::String, "keep", "Island corner uvs: keep or smooth.", {"keep", "smooth"}}},
        .run = [](const Args& a) -> json {
            const bool onFaces = a.positional.empty() && !a.get<bool>("wholeMesh", false) && components::mode() == K::Face
                && std::ranges::any_of(components::selected(K::Face), [](const auto& s) { return !s.second.empty(); });
            // The adjust popup shows the options for what was subdivided.
            lastOp::limitFlag("wholeMesh", !onFaces);
            if (onFaces)
                return editSelected("Subdivide", K::Face, [&](geo::Mesh& m, const Ids& sel, const geo::SymmetryMap* s) {
                    return faces(geo::subdivideFaces(m, withMirror(m, s, sel, K::Face), std::clamp(a.get<int>("levels"), 1, 5),
                                                     a.get<bool>("smooth", false)));
                });
            Graph& g = graph();
            UndoChunk chunk("Subdivide");
            for (const std::string& name : meshObjects(a, "polySubdivide"))
            {
                Node& n = meshArg(name, "polySubdivide");
                PlugRef base = basePlug(n);
                if (!a.get<bool>("smoothMesh", true))
                {
                    g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(geo::subdivideFlat(baseMesh(base), std::clamp(a.get<int>("levels"), 1, 5)))));
                    continue;
                }
                geo::SubdivideOptions o;
                o.levels = std::clamp(a.get<int>("levels"), 1, 5);
                o.keepHardEdges = a.get<bool>("keepHardEdges", false);
                o.uvs = a.get<std::string>("uvs", "fitSurface") == "blend" ? geo::SubdivideUvs::Blend : geo::SubdivideUvs::FitSurface;
                o.uvCorners = a.get<std::string>("uvCorners", "keep") == "smooth" ? geo::SubdivideUvCorners::Smooth : geo::SubdivideUvCorners::Keep;
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(geo::subdivide(baseMesh(base), o))));
            }
            components::clear();
            return nullptr;
        },
        .version = 2,
        // Version 1 always subdivided whole meshes.
        .upgraders = {[](json call) {
            call["wholeMesh"] = true;
            return call;
        }},
    });

    ops::registerCommand({
        .name = "polyMirror",
        .doc = "Mirror whole meshes across a plane facing an axis, welding along the seam. The plane passes through "
               "the object's pivot, the centre of its bounding box or the world origin. The direction positive keeps "
               "the + side and rebuilds the - side from it, cutting faces that cross the plane. negative does the "
               "reverse. both adds a mirrored copy of the whole mesh. flip=True reflects the mesh across the plane "
               "and keeps nothing of the original.",
        .positionalDoc = "objects",
        .flags = {{"axis", "", T::String, "x", "x, y or z.", {"x", "y", "z"}},
                  {"direction", "", T::String, "positive", "positive (+ to -), negative (- to +) or both.", {"positive", "negative", "both"}},
                  {"space", "", T::String, "object",
                   "Where the plane sits: object (through the pivot, object axes), boundingBox (through the mesh's bounding box "
                   "centre, object axes) or world (through the world origin, world axes).",
                   {"object", "boundingBox", "world"}},
                  {"weld", "", T::Bool, true, "Weld points on the plane."},
                  {"tolerance", "", T::Float, 0.001, "Points this close to the plane are cut onto it and welded, cm.", {}, {}, 0.0},
                  {"flip", "", T::Bool, false, "Reflect the mesh across the plane rather than adding a mirrored copy: the original is not kept."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            std::string axis = a.get<std::string>("axis", "x");
            if (axis.size() != 1 || axis[0] < 'x' || axis[0] > 'z')
                throw CommandError("polyMirror: axis must be x, y or z");
            const std::string direction = a.get<std::string>("direction", "positive");
            if (direction != "positive" && direction != "negative" && direction != "both")
                throw CommandError("polyMirror: direction must be positive, negative or both");
            const std::string space = a.get<std::string>("space", "object");
            if (space != "object" && space != "boundingBox" && space != "world")
                throw CommandError("polyMirror: space must be object, boundingBox or world");
            if (space == "world")
                g.evaluate();
            const int ax = axis[0] - 'x';
            UndoChunk chunk("Mirror");
            for (const std::string& name : meshObjects(a, "polyMirror"))
            {
                Node& n = meshArg(name, "polyMirror");
                PlugRef base = basePlug(n);
                geo::Mesh m = baseMesh(base);
                const double offset = mirrorPlaneOffset(n, m, space, ax);
                if (a.get<bool>("flip"))
                {
                    glm::dmat4 reflect(1.0);
                    reflect[ax][ax] = -1.0;
                    reflect[3][ax] = 2.0 * offset;
                    if (space == "world")
                    {
                        const glm::dmat4 w = n.as<glm::dmat4>(Transform::kWorldMatrix);
                        reflect = glm::inverse(w) * reflect * w;
                    }
                    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
                        if (m.pointValid(p))
                            m.setPosition(p, glm::dvec3(reflect * glm::dvec4(m.position(p), 1.0)));
                    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
                        if (m.faceValid(f))
                            m.flipFace(f);
                    g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
                    continue;
                }
                geo::MirrorOptions o;
                o.plane.normal = glm::dvec3(0.0);
                o.plane.normal[ax] = 1.0;
                o.plane.offset = offset;
                o.direction = direction == "positive" ? geo::MirrorDirection::Positive
                            : direction == "negative" ? geo::MirrorDirection::Negative
                                                      : geo::MirrorDirection::Both;
                if (space == "world")
                    o.space = n.as<glm::dmat4>(Transform::kWorldMatrix);
                o.weld = a.get<bool>("weld");
                o.tolerance = std::max(0.0, a.get<double>("tolerance"));
                geo::mirrorMesh(m, o);
                // The result is exactly symmetric, so its pairs are re-found by position on the next edit.
                geo::removeSymmetryLayers(m);
                m.compact();
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "polySeparate",
        .doc = "Split meshes into objects. With edges selected, cuts along them; with vertices, along the edges between them; with "
               "faces, cuts out each connected patch. Parts the selection doesn't cut out stay in the original object. With "
               "nothing selected on the meshes, or with objects named, one object per connected part. Returns the new names.",
        .positionalDoc = "objects",
        .flags = {{"components", "", T::Bool, true, "Cut along the selected edges, vertices or faces. Off splits whole meshes into their connected parts."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const K mode = components::mode();
            if (a.positional.empty() && mode != K::Object && a.get<bool>("components"))
            {
                g.evaluate();
                std::map<NodeId, Ids> selected;
                for (auto& [node, ids] : components::selected(mode))
                    if (Node* n = g.node(node); n && n->type().isA("mesh") && !ids.empty() && modifiers::cage(g, node))
                        selected[node] = ids;
                if (!selected.empty())
                    return separateSelection(g, mode, selected);
            }
            json out = json::array();
            std::vector<NodeId> made;
            for (const std::string& name : meshObjects(a, "polySeparate"))
            {
                Node& n = meshArg(name, "polySeparate");
                g.evaluate();
                std::vector<geo::Mesh> parts = geo::separate(*n.as<MeshPtr>(MeshNode::kOutMesh));
                if (parts.size() < 2)
                    continue;
                for (geo::Mesh& mesh : parts)
                {
                    Node* part = addPart(g, n, std::move(mesh));
                    out.push_back(part->path());
                    made.push_back(part->id());
                }
                isolation::inherit(std::vector<NodeId>(made.end() - std::ptrdiff_t(parts.size()), made.end()), {n.id()});
                g.deleteNode(n.id());
            }
            g.select(made);
            return out;
        },
        .examples = {"selectComponents(\"pTorus1\", edges=[0, 1, 2])\npolySeparate()", "polySeparate(\"pCube1\")"},
        .version = 2,
        // Version 1 ignored the component selection.
        .upgraders = {[](json call) {
            call["components"] = false;
            return call;
        }},
    });

    ops::registerCommand({
        .name = "polySplitEdges",
        .doc = "Open the mesh along the selected edges, keeping it one object. Selected vertices open the edges between them, and a "
               "vertex with no selected neighbour comes apart into one vertex per face. Selected faces come loose along their border.",
        .run = [](const Args&) -> json {
            const K kind = components::mode() == K::Object ? K::Edge : components::mode();
            return editSelected("Split Edges", kind, [&](geo::Mesh& m, const Ids& sel, const geo::SymmetryMap* s) {
                const Ids all = withMirror(m, s, sel, kind);
                const Ids cut = kind == K::Face ? borderEdges(m, all) : components::convert(m, kind, all, K::Edge);
                Ids lone;
                if (kind == K::Vertex)
                {
                    const Ids joined = components::convert(m, K::Edge, cut, K::Vertex);
                    const std::set<Index> skip(joined.begin(), joined.end());
                    std::copy_if(all.begin(), all.end(), std::back_inserter(lone), [&](Index p) { return !skip.contains(p); });
                }
                const geo::EdgeSplit split = geo::splitEdges(m, cut, lone);
                if (split.points.empty())
                    throw CommandError("polySplitEdges: nothing to open. Select two or more connected edges, or an edge that meets a border");
                // The sides of a cut sit in one place, so they are paired again by their neighbours, not their stored keys.
                geo::clearSymmetryKeys(m, split.points);
                if (kind == K::Face)
                    return faces(all);
                if (kind == K::Edge)
                    return edges(split.edges);
                Ids both = all;
                both.insert(both.end(), split.points.begin(), split.points.end());
                std::sort(both.begin(), both.end());
                both.erase(std::unique(both.begin(), both.end()), both.end());
                return points(both);
            });
        },
    });

    ops::registerCommand({
        .name = "polyCombine",
        .doc = "Merge meshes into one object (world space kept). Returns its name.",
        .positionalDoc = "objects",
        .flags = {{"name", "", T::String, nullptr, "Name of the combined mesh."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const std::vector<std::string> names = meshObjects(a, "polyCombine");
            if (names.size() < 2)
                throw CommandError("polyCombine: select at least two meshes, or a group holding them");
            g.evaluate();
            std::vector<geo::Mesh> worldMeshes;
            for (const std::string& name : names)
            {
                Node& n = meshArg(name, "polyCombine");
                geo::Mesh m = *n.as<MeshPtr>(MeshNode::kOutMesh);
                geo::transformMesh(m, n.as<glm::dmat4>(Transform::kWorldMatrix));
                worldMeshes.push_back(std::move(m));
            }
            std::vector<const geo::Mesh*> ptrs;
            for (const geo::Mesh& m : worldMeshes)
                ptrs.push_back(&m);
            geo::Mesh combined = geo::combine(ptrs);
            std::string last = names.back();
            last = last.substr(last.rfind('|') + 1);
            Node* out = g.createNode(*types::find("mesh"), a.get<std::string>("name", last), kNoNode, true);
            g.setValue({out->id(), MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>(std::move(combined))));
            std::vector<NodeId> sources;
            for (const std::string& name : names)
                if (Node* n = g.find(name))
                    sources.push_back(n->id());
            for (NodeId id : sources)
                if (g.node(id))
                    g.deleteNode(id);
            isolation::inherit({out->id()}, sources);
            g.select({out->id()});
            return out->path();
        },
    });

    ops::registerCommand({
        .name = "polyExtract",
        .doc = "Move the selected faces out into new mesh objects (one per source mesh). Returns their names.",
        .run = [](const Args&) -> json {
            Graph& g = graph();
            g.evaluate();
            ComponentMode from = components::mode();
            if (from == K::Object)
                throw CommandError("polyExtract: no faces selected");
            std::map<NodeId, Ids> targets;
            for (auto& [node, ids] : components::selected(from))
                if (Node* n = g.node(node); n && n->type().isA("mesh"))
                    if (MeshPtr cage = modifiers::cage(g, node))
                        if (Ids f = components::convert(*cage, from, ids, K::Face); !f.empty())
                            targets[node] = std::move(f);
            if (targets.empty())
                throw CommandError("polyExtract: no faces selected");
            json out = json::array();
            std::vector<NodeId> made, sources;
            components::clear();
            for (auto& [node, sel] : targets)
            {
                Node& n = *g.node(node);
                PlugRef base = basePlug(n);
                geo::Mesh m = baseMesh(base);
                geo::Mesh part = geo::extractFaces(m, sel);
                part.compact();
                geo::deleteFaces(m, sel);
                m.compact();
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
                Node* piece = g.createNode(n.type(), n.name(), g.parent(n.id()), false);
                for (int attr : {Transform::kTranslate, Transform::kRotate, Transform::kScale, Transform::kRotatePivot, Transform::kScalePivot,
                                 Transform::kRotatePivotTranslate, Transform::kScalePivotTranslate, Transform::kRotateOrder})
                    g.setValue({piece->id(), attr, -1}, g.storedValue({n.id(), attr, -1}));
                g.setValue({piece->id(), MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>(std::move(part))));
                out.push_back(piece->path());
                made.push_back(piece->id());
                sources.push_back(node);
            }
            isolation::inherit(made, sources);
            components::setMode(K::Object);
            g.select(made);
            return out;
        },
    });

    ops::registerCommand({
        .name = "polySoftEdge",
        .doc = "Make the selected edges soft or hard by the angle their faces meet at: sharper than angle turns hard, the "
               "rest soft. 180 softens every edge, 0 hardens every edge. In object mode, whole selected meshes.",
        .flags = {{"angle", "", T::Float, 180.0, "Edges whose faces meet sharper than this turn hard, degrees.", {}, {}, 0.0, 180.0}},
        .run = [](const Args& a) -> json {
            const double angle = a.get<double>("angle");
            return editSelected("Soften/Harden Edges", K::Edge, [&](geo::Mesh& m, const Ids& sel, const geo::SymmetryMap* s) {
                const Ids edges = withMirror(m, s, sel, K::Edge);
                if (angle >= 180.0)
                    geo::setSoftEdges(m, edges);
                else if (angle <= 0.0)
                {
                    std::span<bool> hard = m.edgeAttrs().getOrAdd<bool>(geo::attr::kHard);
                    auto harden = [&](Index e) {
                        if (m.edgeValid(e))
                            hard[e] = true;
                    };
                    if (edges.empty())
                        for (Index e = 0; e < m.edgeCapacity(); ++e)
                            harden(e);
                    for (Index e : edges)
                        harden(e);
                }
                else
                    geo::setHardEdgesByAngle(m, angle, edges);
                // Stored split normals would hide the change.
                if (m.cornerAttrs().has(geo::attr::kNormal))
                    geo::updateCornerNormals(m);
                return EditResult{};
            }, true);
        },
    });

    auto setEdgeWeight = [](const char* label, std::string_view attr, float value) {
        return editSelected(label, K::Edge, [&](geo::Mesh& m, const Ids& sel, const geo::SymmetryMap* s) {
            std::span<float> w = m.edgeAttrs().getOrAdd<float>(attr);
            for (Index e : withMirror(m, s, sel, K::Edge))
                if (m.edgeValid(e))
                    w[e] = value;
            return edges(sel);
        });
    };

    ops::registerCommand({
        .name = "polyCrease",
        .doc = "Set the subdivision crease of the selected edges. Each subdivision level spends 1 of it, so 1 is sharp for "
               "one level and smooth after, and 10 stays sharp. 0 removes the crease.",
        .flags = {{"value", "v", T::Float, 10.0, "Crease: levels the edge stays sharp for.", {}, {}, 0.0, 10.0}},
        .run = [setEdgeWeight](const Args& a) -> json {
            return setEdgeWeight("Crease Edges", geo::attr::kCrease, float(a.get<double>("value")));
        },
    });

    ops::registerCommand({
        .name = "inkMarkEdges",
        .doc = "Mark the selected edges for Ink: Line Sets with strokes and strokeMarked draw them as strokes, and inkBake bakes them. "
               "With clear, unmarks them.",
        .flags = {{"clear", "c", T::Bool, false, "Unmark them."}},
        .run = [setEdgeWeight](const Args& a) -> json {
            return setEdgeWeight("Mark Ink Edges", "inkEdge", a.get<bool>("clear", false) ? 0.0f : 1.0f);
        },
    });

    ops::registerCommand({
        .name = "polyBevelWeight",
        .doc = "Set the bevel weight of the selected edges, read by Auto Bevel in weight mode (it bevels edges above its "
               "weightThreshold).",
        .flags = {{"value", "v", T::Float, 1.0, "Bevel weight, 0 to 1.", {}, {}, 0.0, 1.0}},
        .run = [setEdgeWeight](const Args& a) -> json {
            return setEdgeWeight("Bevel Weight", geo::attr::kBevelWeight, float(a.get<double>("value")));
        },
    });

    ops::registerCommand({
        .name = "polyDuplicateFaces",
        .doc = "Copy the selected faces into a separate shell of the same mesh and select the copies.",
        .run = [](const Args&) -> json {
            return editSelected("Duplicate Faces", K::Face, [&](geo::Mesh& m, const Ids& sel, const geo::SymmetryMap* s) {
                geo::Mesh part = geo::extractFaces(m, withMirror(m, s, sel, K::Face));
                part.compact();
                const Index first = m.faceCapacity();
                m.append(part);
                Ids made;
                for (Index f = first; f < m.faceCapacity(); ++f)
                    if (m.faceValid(f))
                        made.push_back(f);
                return faces(std::move(made));
            });
        },
    });

    ops::registerCommand({
        .name = "polyConnect",
        .doc = "Connect selected vertices that share a face with new edges, or the midpoints of selected edges across their faces.",
        .run = [](const Args&) -> json {
            K kind = components::mode() == K::Vertex ? K::Vertex : K::Edge;
            return editSelected("Connect", kind, [&](geo::Mesh& m, const Ids& sel, const geo::SymmetryMap* s) {
                Ids all = withMirror(m, s, sel, kind);
                Ids pts;
                if (kind == K::Edge)
                {
                    for (Index e : all)
                        if (m.edgeValid(e))
                            pts.push_back(m.splitEdge(e, 0.5));
                }
                else
                    pts = all;
                return edges(geo::connectPoints(m, pts));
            });
        },
    });
}
} // namespace lila::scene::detail
