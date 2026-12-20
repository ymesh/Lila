#include "ops/Command.h"
#include "core/Log.h"
#include "core/Profile.h"
#include "geo/BoundingShapes.h"
#include "geo/MultiBox.h"
#include "geo/Primitives.h"
#include "scene/ComponentPick.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/MeshEditInternal.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/TransformOps.h"

#include <glm/gtc/constants.hpp>

#include <cstdio>
#include <limits>
#include <map>
#include <set>

namespace lila::scene
{
namespace
{
using A = ArgType;

struct Job
{
    NodeId owner = kNoNode;
    std::vector<glm::dvec3> points;
};

void addWorldPoints(const Node& n, const geo::Mesh& mesh, std::vector<glm::dvec3>& out)
{
    glm::dmat4 w = n.as<glm::dmat4>(Transform::kWorldMatrix);
    for (geo::Index p = 0; p < mesh.pointCapacity(); ++p)
        if (mesh.pointValid(p))
            out.push_back(glm::dvec3(w * glm::dvec4(mesh.position(p), 1.0)));
}

/**
 * The selected components of one mesh as vertex sets. With the mesh's symmetry on and the selection clear of the mirror
 * plane, symmetry "perSide" gives one set per side and "clickedSide" only the side clicked; "selection", or a selection
 * across the plane, gives one set.
 */
std::vector<components::Ids> componentSides(const Node& n, const MeshPtr& cage, ComponentMode mode, const components::Ids& ids,
                                            const std::string& symmetry)
{
    const components::Ids all = components::convert(*cage, mode, ids, ComponentMode::Vertex);
    if (symmetry == "selection")
        return {all};
    const components::Ids driving = drivingSide(n.id(), mode, ids, cage);
    if (driving.size() == ids.size())
        return {all};
    if (symmetry == "clickedSide")
        return {components::convert(*cage, mode, driving, ComponentMode::Vertex)};
    geo::Mesh m = *cage;
    const std::optional<geo::SymmetryMap> sym = detail::symmetryFor(n, m);
    if (!sym)
        return {all};
    std::map<int, components::Ids> byWedge;
    for (geo::Index p : all)
        byWedge[sym->wedge(p)].push_back(p);
    std::vector<components::Ids> out;
    for (auto& [wedge, pts] : byWedge)
        out.push_back(std::move(pts));
    return out;
}

/** One job per mesh: whole meshes at or under the selection, or the selected components in a component mode (split per componentSides). */
std::vector<Job> gather(Graph& g, const std::vector<std::string>& names, const std::string& symmetry)
{
    g.evaluate();
    std::vector<Job> jobs;
    ComponentMode mode = components::mode();
    if (mode != ComponentMode::Object)
    {
        for (auto& [id, ids] : components::selected(mode))
        {
            Node* n = g.node(id);
            MeshPtr cage = n && n->type().isA("mesh") ? modifiers::cage(g, id) : nullptr;
            if (!cage || ids.empty())
                continue;
            glm::dmat4 w = n->as<glm::dmat4>(Transform::kWorldMatrix);
            for (const components::Ids& side : componentSides(*n, cage, mode, ids, symmetry))
            {
                Job job{id, {}};
                for (geo::Index p : side)
                    if (cage->pointValid(p))
                        job.points.push_back(glm::dvec3(w * glm::dvec4(cage->position(p), 1.0)));
                jobs.push_back(std::move(job));
            }
        }
        return jobs;
    }
    std::set<NodeId> seen;
    for (const std::string& name : names)
    {
        Node* top = g.find(name);
        if (!top)
            throw CommandError("boundingMesh: no node named '" + name + "'");
        std::vector<NodeId> ids{top->id()};
        for (NodeId d : g.descendants(top->id()))
            ids.push_back(d);
        for (NodeId id : ids)
        {
            Node* n = g.node(id);
            if (!n->type().isA("mesh") || selectionMask::isCollisionName(n->name()) || !seen.insert(id).second)
                continue;
            if (MeshPtr mesh = n->as<MeshPtr>(MeshNode::kOutMesh))
            {
                Job job{id, {}};
                addWorldPoints(*n, *mesh, job.points);
                if (!job.points.empty())
                    jobs.push_back(std::move(job));
            }
        }
    }
    return jobs;
}

std::string autoPrefix(const std::string& shape)
{
    if (shape == "box")
        return "UBX_";
    if (shape == "sphere")
        return "USP_";
    if (shape == "capsule")
        return "UCP_";
    return "UCX_";
}

/** UE pairs UCX_Name, UCX_Name_01, UCX_Name_02... with the mesh Name, so extra shapes get a two-digit suffix. */
std::string freeName(const Graph& g, const std::string& base)
{
    if (g.findAll(base).empty())
        return base;
    for (int i = 1;; ++i)
    {
        char suffix[8];
        std::snprintf(suffix, sizeof suffix, "_%02d", i);
        if (g.findAll(base + suffix).empty())
            return base + suffix;
    }
}

glm::dmat3 rotationOf(const Node& n)
{
    glm::dmat3 m(n.as<glm::dmat4>(Transform::kWorldMatrix));
    for (int i = 0; i < 3; ++i)
        m[i] = glm::length(m[i]) > 1e-12 ? glm::normalize(m[i]) : glm::dvec3(0.0);
    m[2] = glm::normalize(glm::cross(m[0], m[1]));
    m[1] = glm::cross(m[2], m[0]);
    return m;
}

struct Placed
{
    geo::Mesh mesh;
    glm::dmat3 axes{1.0};
    glm::dvec3 center{0.0};
    /** Generator node type and its settings, kept with generator=True. Empty for the hull. */
    std::string generator;
    json settings;
};

Placed solve(Graph& g, const Job& job, const Args& a)
{
    const std::string shape = a.get<std::string>("shape", "box");
    const std::string orient = a.get<std::string>("orient", "fit");
    const double offset = a.get<double>("offset", 0.0);
    glm::dvec3 axisOffset(0.0);
    if (a.has("axisOffset"))
        axisOffset = {a.flags["axisOffset"][0], a.flags["axisOffset"][1], a.flags["axisOffset"][2]};
    const int segments = std::max(3, a.get<int>("segments", 16));

    if (shape == "hull")
    {
        Placed p;
        p.mesh = geo::convexHullMesh(job.points, a.get<int>("maxHullPoints", 32), offset);
        if (p.mesh.numFaces() == 0)
        {
            const std::string owner = g.node(job.owner)->name();
            const std::string count = std::to_string(job.points.size());
            throw CommandError(job.points.size() < 4
                                   ? "boundingMesh: a hull needs at least 4 vertices not all on one plane; " + owner + " has " + count
                                   : "boundingMesh: the " + count + " vertices on " + owner + " lie on one plane, so they have no hull. Add a vertex off that plane");
        }
        glm::dvec3 lo(std::numeric_limits<double>::max()), hi(-lo);
        for (geo::Index i = 0; i < p.mesh.pointCapacity(); ++i)
            if (p.mesh.pointValid(i))
                lo = glm::min(lo, p.mesh.position(i)), hi = glm::max(hi, p.mesh.position(i));
        p.center = (lo + hi) * 0.5;
        for (geo::Index i = 0; i < p.mesh.pointCapacity(); ++i)
            if (p.mesh.pointValid(i))
                p.mesh.setPosition(i, p.mesh.position(i) - p.center);
        return p;
    }

    geo::OrientedBox box;
    if (orient == "world")
        box = geo::boxInFrame(job.points, glm::dmat3(1.0));
    else if (orient == "object")
        box = geo::boxInFrame(job.points, rotationOf(*g.node(job.owner)));
    else if (orient == "fit")
    {
        std::optional<geo::OrientedBox> fit = geo::minimumVolumeBox(job.points);
        if (!fit)
            throw CommandError("boundingMesh: need at least two points");
        box = *fit;
    }
    else
        throw CommandError("boundingMesh: orient must be fit, world or object, got '" + orient + "'");

    if (shape == "box")
    {
        glm::dvec3 size = glm::max(box.size + 2.0 * (glm::dvec3(offset) + axisOffset), glm::dvec3(1e-4));
        return {geo::makeCube({size.x, size.y, size.z}), box.axes, box.center, "polyCube",
                {{"width", size.x}, {"height", size.y}, {"depth", size.z}}};
    }
    if (shape == "sphere")
    {
        geo::RoundShape s = geo::minimumSphere(job.points);
        double r = std::max(s.radius + offset, 1e-4);
        int rings = std::max(2, segments / 2);
        return {geo::makeSphere({r, segments, rings}), orient == "fit" ? glm::dmat3(1.0) : box.axes, s.center, "polySphere",
                {{"radius", r}, {"subdivisionsAxis", segments}, {"subdivisionsHeight", rings}}};
    }

    const std::string axisName = a.get<std::string>("axis", "auto");
    int axis = axisName == "x" ? 0 : axisName == "y" ? 1 : axisName == "z" ? 2 : -1;
    if (axis < 0 && axisName != "auto")
        throw CommandError("boundingMesh: axis must be auto, x, y or z, got '" + axisName + "'");
    if (shape != "cylinder" && shape != "capsule")
        throw CommandError("boundingMesh: shape must be box, sphere, capsule, cylinder or hull, got '" + shape + "'");
    geo::RoundShape s = shape == "cylinder" ? geo::fitCylinder(job.points, box.axes, axis) : geo::fitCapsule(job.points, box.axes, axis);
    // The shape's own axes are a cyclic shift of the box's, so the box column it runs along is the matching pad.
    int along = 0;
    for (int i = 0; i < 3; ++i)
        if (std::abs(glm::dot(s.axes[1], box.axes[i])) > 0.5)
            along = i;
    double radialPad = offset + std::max(axisOffset[(along + 1) % 3], axisOffset[(along + 2) % 3]);
    double r = std::max(s.radius + radialPad, 1e-4);
    double h = std::max(s.height + 2.0 * (offset + axisOffset[along]), 1e-4);
    if (shape == "cylinder")
        return {geo::makeCylinder({r, h, segments}), s.axes, s.center, "polyCylinder",
                {{"radius", r}, {"height", h}, {"subdivisionsAxis", segments}}};
    h = std::max(h, 2.0 * r);
    int caps = std::max(2, segments / 4);
    return {geo::makeCapsule({r, h, segments, 1, caps}), s.axes, s.center, "polyCapsule",
            {{"radius", r}, {"height", h}, {"subdivisionsAxis", segments}, {"subdivisionsCaps", caps}}};
}

/** The mesh node for a solved shape. Only a kept generator gives it uvs. */
Node* build(Graph& g, Placed& p, const std::string& name, bool history)
{
    Node* mesh = g.createNode(*types::find("mesh"), freeName(g, name), kNoNode, false);
    if (history && !p.generator.empty())
    {
        const NodeType* genType = types::find(p.generator);
        Node* gen = g.createNode(*genType, {}, kNoNode, true);
        for (auto& [attr, value] : p.settings.items())
            g.setValue({gen->id(), genType->attrIndex(attr), -1}, fromJson(genType->attrs[genType->attrIndex(attr)], value));
        g.connect({gen->id(), static_cast<GeneratorNode*>(gen)->outAttr, -1}, {mesh->id(), MeshNode::kInMesh, -1});
    }
    else
    {
        p.mesh.cornerAttrs().remove(geo::attr::uvName(0));
        p.mesh.edgeAttrs().remove(geo::attr::kSeam);
        g.setValue({mesh->id(), MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>(std::move(p.mesh))));
    }
    g.setValue({mesh->id(), Transform::kTranslate, -1}, p.center);
    g.setValue({mesh->id(), Transform::kRotate, -1}, xformops::closestEuler(p.axes, RotateOrder::XYZ, glm::dvec3(0.0)));
    return mesh;
}
/** World-space copy of the mesh node's output. */
geo::Mesh worldMesh(const Node& n, const geo::Mesh& mesh)
{
    geo::Mesh out = mesh;
    glm::dmat4 w = n.as<glm::dmat4>(Transform::kWorldMatrix);
    for (geo::Index p = 0; p < out.pointCapacity(); ++p)
        if (out.pointValid(p))
            out.setPosition(p, glm::dvec3(w * glm::dvec4(out.position(p), 1.0)));
    return out;
}

/** Meshes at or under the named nodes, collision shapes excluded. */
std::vector<NodeId> meshesUnder(Graph& g, const std::vector<std::string>& names)
{
    std::vector<NodeId> out;
    std::set<NodeId> seen;
    for (const std::string& name : names)
    {
        Node* top = g.find(name);
        if (!top)
            throw CommandError("multiBoxBounds: no node named '" + name + "'");
        std::vector<NodeId> ids{top->id()};
        for (NodeId d : g.descendants(top->id()))
            ids.push_back(d);
        for (NodeId id : ids)
            if (Node* n = g.node(id); n->type().isA("mesh") && !selectionMask::isCollisionName(n->name()) && seen.insert(id).second)
                out.push_back(id);
    }
    return out;
}

Placed placeChunk(const geo::BoxChunk& c)
{
    if (c.hull)
    {
        Placed p;
        p.mesh = c.hullMesh;
        glm::dvec3 lo(std::numeric_limits<double>::max()), hi(-lo);
        for (geo::Index i = 0; i < p.mesh.pointCapacity(); ++i)
            if (p.mesh.pointValid(i))
                lo = glm::min(lo, p.mesh.position(i)), hi = glm::max(hi, p.mesh.position(i));
        p.center = (lo + hi) * 0.5;
        for (geo::Index i = 0; i < p.mesh.pointCapacity(); ++i)
            if (p.mesh.pointValid(i))
                p.mesh.setPosition(i, p.mesh.position(i) - p.center);
        return p;
    }
    glm::dvec3 size = glm::max(c.box.size, glm::dvec3(1e-4));
    return {geo::makeCube({size.x, size.y, size.z}), c.box.axes, c.box.center, "polyCube",
            {{"width", size.x}, {"height", size.y}, {"depth", size.z}}};
}

json chunkJson(const geo::BoxChunk& c)
{
    json axes = json::array();
    for (int i = 0; i < 3; ++i)
        axes.push_back({c.box.axes[i].x, c.box.axes[i].y, c.box.axes[i].z});
    return {{"center", {c.box.center.x, c.box.center.y, c.box.center.z}},
            {"size", {c.box.size.x, c.box.size.y, c.box.size.z}},
            {"axes", axes},
            {"hull", c.hull},
            {"fill", c.fill}};
}

geo::MultiBoxOptions multiBoxOptions(const Args& a)
{
    geo::MultiBoxOptions o;
    o.maxBoxes = std::max(1, a.get<int>("maxBoxes", 8));
    o.minFill = std::clamp(a.get<double>("minFill", 0.85), 0.05, 1.0);
    o.minBoxSize = std::max(0.0, a.get<double>("minBoxSize", 0.0));
    o.resolution = std::clamp(a.get<int>("resolution", 48), 8, 256);
    o.oriented = a.get<bool>("oriented", true);
    o.padding = a.get<double>("padding", 0.0);
    o.shape = a.get<std::string>("shape", "auto");
    if (o.shape != "box" && o.shape != "hull" && o.shape != "auto")
        throw CommandError("multiBoxBounds: shape must be box, hull or auto, got '" + o.shape + "'");
    o.maxHullPoints = a.get<int>("maxHullPoints", 32);
    return o;
}
} // namespace

void registerBoundingMeshCommands()
{
    ops::registerCommand({
        .name = "boundingMesh",
        .doc = "Wrap the selection's points in a fitted shape, ready to go to Unreal as collision. Orientation is solved from the "
               "points alone (minimum-volume box), so frozen and unfrozen geometry behave the same, and every point is inside. "
               "Works on objects (every mesh at or under them) or on selected vertices, edges or faces, which get one shape per mesh "
               "around their vertices. Returns the new meshes.",
        .positionalDoc = "objects",
        .flags = {
            {"shape", "s", A::String, "box", "box, sphere, capsule, cylinder or hull.", {"box", "sphere", "capsule", "cylinder", "hull"}},
            {"offset", "o", A::Float, 0.0, "Padding pushed out on every side, cm."},
            {"axisOffset", "ao", A::Vec3, nullptr, "Extra padding per box axis, added to offset, cm."},
            {"orient", "or", A::String, "fit", "fit (tightest box from the points), world or object (the owner's axes).",
             {"fit", "world", "object"}},
            {"axis", "ax", A::String, "auto", "Axis a capsule or cylinder runs along: auto (smallest), x, y or z of the box.",
             {"auto", "x", "y", "z"}},
            {"perObject", "po", A::Bool, false, "One shape per mesh instead of one around everything. Component selections always get one per mesh."},
            {"symmetry", "sym", A::String, "perSide",
             "Components on a mesh with symmetry on, selected clear of the mirror plane: perSide (one shape per side), clickedSide "
             "(only the side clicked) or selection (one shape around all of them).",
             {"perSide", "clickedSide", "selection"}},
            {"nameFromSelection", "ns", A::Bool, true, "Name after the mesh it wraps, so Unreal pairs it as that mesh's collision."},
            {"name", "n", A::String, "Collision", "Base name when not named from the selection."},
            {"prefix", "p", A::String, "auto", "Put before the name. auto picks Unreal's: UBX_, USP_, UCP_, or UCX_ for cylinders and hulls."},
            {"parent", "pa", A::Bool, true, "Parent under the mesh it wraps, keeping it in place."},
            {"segments", "sg", A::Int, 16, "Segments around a sphere, capsule or cylinder.", {}, {}, 3.0},
            {"maxHullPoints", "mh", A::Int, 32, "Most points a hull keeps.", {}, {}, 4.0},
            {"generator", "g", A::Bool, false, "Keep the primitive's generator so its size stays editable."},
        },
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = Graph::current();
            std::vector<std::string> names = a.objects();
            if (names.empty() && components::mode() == ComponentMode::Object)
                throw CommandError("boundingMesh: select some objects or components");
            std::vector<Job> jobs = gather(g, names, a.get<std::string>("symmetry", "perSide"));
            if (jobs.empty())
                throw CommandError("boundingMesh: no mesh points in the selection");
            const bool fromComponents = components::mode() != ComponentMode::Object;
            if (!fromComponents && !a.get<bool>("perObject", false) && jobs.size() > 1)
            {
                NodeId owner = jobs[0].owner;
                if (Node* first = names.empty() ? nullptr : g.find(names[0]); first && components::mode() == ComponentMode::Object)
                    owner = first->id();
                Job merged{owner, {}};
                for (Job& j : jobs)
                    merged.points.insert(merged.points.end(), j.points.begin(), j.points.end());
                jobs = {std::move(merged)};
            }

            std::string shape = a.get<std::string>("shape", "box");
            std::string prefix = a.get<std::string>("prefix", "auto");
            if (prefix == "auto")
                prefix = autoPrefix(shape);
            json out = json::array();
            std::vector<NodeId> made;
            std::string skipped;
            for (const Job& job : jobs)
            {
                Placed placed;
                try
                {
                    placed = solve(g, job, a);
                }
                catch (const CommandError& e)
                {
                    // One mesh with too few components should not cost the others their shapes.
                    if (jobs.size() == 1)
                        throw;
                    log::warn("{}", e.what());
                    skipped = e.what();
                    continue;
                }
                std::string base = a.get<bool>("nameFromSelection", true) ? g.node(job.owner)->name() : a.get<std::string>("name", "Collision");
                if (auto colon = base.rfind(':'); colon != std::string::npos)
                    base = base.substr(colon + 1);
                Node* mesh = build(g, placed, prefix + base, a.get<bool>("generator", false));
                if (a.get<bool>("parent", true))
                    g.setParent(mesh->id(), job.owner, true);
                out.push_back(mesh->path());
                made.push_back(mesh->id());
            }
            if (made.empty())
                throw CommandError(skipped);
            if (fromComponents)
                components::setMode(ComponentMode::Object);
            g.select(made);
            return out;
        },
    });
    ops::setAdjustable("boundingMesh");

    ops::registerCommand({
        .name = "multiBoxBounds",
        .doc = "Split each mesh at or under the selection into chunks that largely conform to boxes and create one collision shape per "
               "chunk, named UCX_<mesh>_01, _02 and so on and parented under the mesh. The mesh is voxelized (open and overlapping shells "
               "work), merged into regions, refit with minimum-volume boxes and split or merged until each chunk is full enough, never "
               "exceeding maxBoxes. Every point of the mesh lies inside some shape. With preview, nothing is created and the boxes come "
               "back as JSON. Returns the new meshes with the box count, average fill and coverage.",
        .positionalDoc = "objects",
        .flags = {
            {"maxBoxes", "mb", A::Int, 8, "Most shapes per mesh.", {}, {}, 1.0},
            {"minFill", "mf", A::Float, 0.85, "Occupied volume over box volume a chunk should reach before it stops being split and may be merged.", {}, {}, 0.05, 1.0},
            {"minBoxSize", "ms", A::Float, 0.0, "Smallest extent a split may leave, cm; 0 is two voxels.", {}, {}, 0.0},
            {"resolution", "res", A::Int, 48, "Voxels along the longest side of the mesh.", {}, {}, 8.0, 256.0},
            {"oriented", "or", A::Bool, true, "Fit each chunk with its own minimum-volume frame. Off keeps every box on the world axes."},
            {"padding", "pd", A::Float, 0.0, "Pushed out on every side of each shape, cm."},
            {"shape", "s", A::String, "auto", "box, hull, or auto (a box unless the chunk's convex hull is clearly smaller).", {"box", "hull", "auto"}},
            {"maxHullPoints", "mh", A::Int, 32, "Most points a hull keeps.", {}, {}, 4.0},
            {"preview", "pv", A::Bool, false, "Create nothing and return the boxes as JSON."},
            {"nameFromSelection", "ns", A::Bool, true, "Name after the mesh it wraps, so Unreal pairs the shapes as that mesh's collision."},
            {"name", "n", A::String, "Collision", "Base name when not named from the selection."},
            {"prefix", "p", A::String, "UCX_", "Put before the name."},
            {"parent", "pa", A::Bool, true, "Parent under the mesh it wraps, keeping it in place."},
            {"generator", "g", A::Bool, false, "Keep each box's polyCube generator so its size stays editable."},
        },
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = Graph::current();
            std::vector<std::string> names = a.objects();
            if (names.empty())
                throw CommandError("multiBoxBounds: select some objects");
            g.evaluate();
            std::vector<NodeId> owners = meshesUnder(g, names);
            geo::MultiBoxOptions opts = multiBoxOptions(a);
            const bool preview = a.get<bool>("preview", false);
            const std::string prefix = a.get<std::string>("prefix", "UCX_");

            json meshes = json::array(), boxes = json::array();
            std::vector<NodeId> made;
            size_t count = 0;
            double fillSum = 0.0, coverageSum = 0.0;
            int solved = 0;
            for (NodeId owner : owners)
            {
                Node* n = g.node(owner);
                MeshPtr mesh = n->as<MeshPtr>(MeshNode::kOutMesh);
                if (!mesh || mesh->numFaces() == 0)
                    continue;
                geo::MultiBoxResult r = geo::multiBoxDecompose(worldMesh(*n, *mesh), opts);
                if (r.chunks.empty())
                    continue;
                ++solved;
                count += r.chunks.size();
                fillSum += r.averageFill;
                coverageSum += r.coverage;
                std::string base = a.get<bool>("nameFromSelection", true) ? n->name() : a.get<std::string>("name", "Collision");
                if (auto colon = base.rfind(':'); colon != std::string::npos)
                    base = base.substr(colon + 1);
                int serial = 0;
                for (const geo::BoxChunk& c : r.chunks)
                {
                    if (preview)
                    {
                        boxes.push_back(chunkJson(c));
                        continue;
                    }
                    std::string name;
                    do
                    {
                        char suffix[8];
                        std::snprintf(suffix, sizeof suffix, "_%02d", ++serial);
                        name = prefix + base + suffix;
                    } while (!g.findAll(name).empty());
                    Placed placed = placeChunk(c);
                    Node* shape = build(g, placed, name, a.get<bool>("generator", false));
                    if (a.get<bool>("parent", true))
                        g.setParent(shape->id(), owner, true);
                    meshes.push_back(shape->path());
                    made.push_back(shape->id());
                }
            }
            if (solved == 0)
                throw CommandError("multiBoxBounds: no mesh faces in the selection");
            json out = {{"boxCount", count}, {"averageFill", fillSum / solved}, {"coverage", coverageSum / solved}};
            if (preview)
                out["boxes"] = boxes;
            else
            {
                out["meshes"] = meshes;
                g.select(made);
            }
            return out;
        },
    });
    ops::setAdjustable("multiBoxBounds");
}
} // namespace lila::scene
