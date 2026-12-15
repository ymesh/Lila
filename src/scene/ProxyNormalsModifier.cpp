#include "ops/Command.h"
#include "ops/Undo.h"
#include "geo/ColorSets.h"
#include "geo/Mesh.h"
#include "geo/ProxyNormals.h"
#include "scene/AttrBuilders.h"
#include "scene/Graph.h"
#include "scene/Materials.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/Transform.h"

#include <map>
#include <span>

namespace lila::scene
{
using namespace attrdefs;

namespace
{
const std::vector<std::string> kSources = {"hull", "sphere", "capsule", "mesh"};

int proxyAttr(const Node& n, const char* name) { return n.type().attrIndex(name); }

geo::ProxyNormalOptions optionsOf(const Node& n)
{
    geo::ProxyNormalOptions o;
    o.source = geo::ProxySource(std::clamp<int64_t>(n.as<int64_t>(proxyAttr(n, "source")), 0, 3));
    o.smoothness = std::max(0.0, n.as<double>(proxyAttr(n, "smoothness")));
    o.mix = std::clamp(n.as<double>(proxyAttr(n, "mix")), 0.0, 1.0);
    o.weightSet = n.as<std::string>(proxyAttr(n, "weightSet"));
    return o;
}

geo::Mesh runProxyNormals(const geo::Mesh& in, const Node& n)
{
    geo::Mesh out = in;
    geo::ProxyNormalOptions o = optionsOf(n);
    MeshPtr source;
    if (o.source == geo::ProxySource::Mesh)
    {
        source = n.as<MeshPtr>(proxyAttr(n, "sourceMesh"));
        if (!source)
            throw std::runtime_error("no source mesh: pick one with proxyNormalsSource");
        o.mesh = source.get();
        o.meshToTarget = glm::inverse(n.as<glm::dmat4>(proxyAttr(n, "targetMatrix"))) * n.as<glm::dmat4>(proxyAttr(n, "sourceMatrix"));
    }
    geo::applyProxyNormals(out, o);
    if (n.as<bool>(proxyAttr(n, "outlineNormals")))
        geo::writeOutlineNormals(out);
    return out;
}

void connectProxySource(Graph& g, Node& mod, Node& source)
{
    const NodeId target = modifiers::meshOf(g, mod.id());
    if (target == source.id())
        throw CommandError("proxyNormalsSource: a mesh can't be its own proxy");
    g.connect({source.id(), MeshNode::kOutMesh, -1}, {mod.id(), proxyAttr(mod, "sourceMesh"), -1}, true);
    g.connect({source.id(), Transform::kWorldMatrix, -1}, {mod.id(), proxyAttr(mod, "sourceMatrix"), -1}, true);
    if (Node* t = g.node(target))
        g.setValue({mod.id(), proxyAttr(mod, "targetMatrix"), -1}, t->as<glm::dmat4>(Transform::kWorldMatrix));
    g.setValue({mod.id(), proxyAttr(mod, "source"), -1}, int64_t(geo::ProxySource::Mesh));
}

Node& proxyMeshArg(Graph& g, const std::string& name, const char* cmd)
{
    Node* n = g.find(name);
    if (n && !n->type().isA("mesh"))
        for (NodeId c : g.children(n->id()))
            if (g.node(c)->type().isA("mesh"))
            {
                n = g.node(c);
                break;
            }
    if (!n || !n->type().isA("mesh"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a mesh");
    return *n;
}
} // namespace

void registerProxyNormalsModifier()
{
    if (types::find("proxyNormalsModifier"))
        return;
    NodeType t;
    t.name = "proxyNormalsModifier";
    t.icon = "sphere";
    t.doc = "Proxy Normals: shading normals from a soft stand-in for the mesh (its blurred hull, a sphere, a capsule or another "
            "mesh), so stylized hair, faces and foliage shade as one simple volume. Live: follows the mesh and the source.";
    t.ownAttrs = {
        {.name = "inMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrHidden},
        param("enabled", PlugType::Bool, true, "Turn the modifier off without removing it."),
        {.name = "exportEnabled", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrStorable,
         .doc = "Apply the modifier when exporting."},
        param("source", PlugType::Enum, int64_t(0),
              "hull blurs the mesh into a soft blob; sphere and capsule fit round it; mesh takes the closest point of another mesh.",
              kSources),
        param("smoothness", PlugType::Float, 0.0, "Hull: blur radius, cm. Larger is rounder. 0 picks a fifth of the mesh's size.", 0.0),
        param("mix", PlugType::Float, 1.0, "0 keeps the mesh's own normals, 1 takes the proxy's.", 0.0, 1.0),
        {.name = "weightSet", .type = PlugType::String, .defaultValue = std::string(), .flags = AttrInput | AttrStorable,
         .doc = "Colour set whose red scales mix, to paint where the proxy applies. Empty applies it everywhere."},
        param("outlineNormals", PlugType::Bool, false,
              "Also write smooth normals that never split into the colour set outlineNormal, for inverted hull outlines."),
        {.name = "sourceMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput,
         .doc = "Mesh source: its outMesh. Set it with proxyNormalsSource."},
        {.name = "sourceMatrix", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrHidden},
        {.name = "targetMatrix", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrStorable | AttrHidden},
        {.name = "outMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrOutput | AttrHidden},
    };
    const int out = int(t.ownAttrs.size()) - 1;
    t.create = [out] {
        auto n = std::make_unique<ModifierNode>();
        n->apply = runProxyNormals;
        n->outAttr = out;
        return n;
    };
    types::registerType(std::move(t));
}

void registerOutlineModifier()
{
    if (types::find("outlineModifier"))
        return;
    NodeType t;
    t.name = "outlineModifier";
    t.icon = "circle-dashed";
    t.doc = "Outline: turns the mesh into an inverted hull outline, pushed out along smooth normals that never split, faces "
            "inside out. Give it an unlit material; in Unreal M_LilaOutline can widen it further.";
    t.ownAttrs = {
        {.name = "inMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrHidden},
        param("enabled", PlugType::Bool, true, "Turn the modifier off without removing it."),
        {.name = "exportEnabled", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrStorable,
         .doc = "Apply the modifier when exporting."},
        param("width", PlugType::Float, 0.25, "Line width, cm.", 0.0),
        {.name = "weightSet", .type = PlugType::String, .defaultValue = std::string(), .flags = AttrInput | AttrStorable,
         .doc = "Colour set whose red scales the width, to thin the line in places. Empty keeps it even."},
        {.name = "outMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrOutput | AttrHidden},
    };
    const int out = int(t.ownAttrs.size()) - 1;
    t.create = [out] {
        auto n = std::make_unique<ModifierNode>();
        n->apply = [](const geo::Mesh& in, const Node& self) {
            return geo::outlineHull(in, std::max(0.0, self.as<double>(proxyAttr(self, "width"))), self.as<std::string>(proxyAttr(self, "weightSet")));
        };
        n->outAttr = out;
        return n;
    };
    types::registerType(std::move(t));
}

/**
 * Gives each material slot of the source its own hull material: the line colour mixed toward the slot material's base
 * colour times darken. The hull keeps the source's faces in order, so the source's slots pick the faces.
 */
template <typename MakeMaterial>
void surfaceHullMaterials(Graph& g, const Node& source, const Node& outline, const json& color, double fromSurface, double darken,
                          const MakeMaterial& make)
{
    g.evaluate();
    const MeshPtr& mesh = source.as<MeshPtr>(MeshNode::kOutMesh);
    if (!mesh || !color.is_array() || color.size() != 3)
        return;
    const std::span<const int32_t> slots = mesh->faceAttrs().get<int32_t>(geo::attr::kMaterial);
    const std::vector<std::string>& names = mesh->materialNames();
    std::map<int32_t, std::vector<int64_t>> faces;
    int64_t compactIndex = 0;
    for (geo::Index f = 0; f < mesh->faceCapacity(); ++f)
        if (mesh->faceValid(f))
        {
            const int32_t slot = f < slots.size() ? slots[f] : 0;
            faces[slot].push_back(compactIndex++);
        }
    for (const auto& [slot, list] : faces)
    {
        if (slot < 0 || size_t(slot) >= names.size())
            continue;
        const Node* m = materials::find(g, names[size_t(slot)]);
        if (!m)
            continue;
        const glm::dvec3 base = m->as<glm::dvec3>(m->type().attrIndex("baseColor"));
        json mixed = json::array();
        for (int c = 0; c < 3; ++c)
            mixed.push_back(color[c].get<double>() * (1.0 - fromSurface) + base[c] * darken * fromSurface);
        const std::string name = names[size_t(slot)] + "Outline";
        make(name, mixed);
        ops::execute("assignMaterial", {{"args", {name, outline.path()}}, {"faces", list}});
    }
}

void registerProxyNormalsCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "proxyNormals",
        .doc = "Proxy Normals: shade meshes as one soft volume with normals from their blurred hull, a sphere, a capsule or "
               "another mesh (from). Adds a live proxyNormals modifier to each mesh; bake writes the normals into the mesh instead. "
               "For stylized hair, anime faces and foliage. Returns the modifiers, or the meshes when baked.",
        .positionalDoc = "meshes...",
        .flags = {
            {"source", "s", T::String, "hull", "hull, sphere, capsule or mesh (with from).", kSources},
            {"from", "f", T::String, "", "Mesh to take normals from; sets source to mesh."},
            {"smoothness", "sm", T::Float, 0.0, "Hull: blur radius, cm. 0 picks a fifth of the mesh's size.", {}, {}, 0.0},
            {"mix", "m", T::Float, 1.0, "0 keeps the mesh's own normals, 1 takes the proxy's.", {}, {}, 0.0, 1.0},
            {"weightSet", "w", T::String, "", "Colour set whose red scales mix."},
            {"outline", "o", T::Bool, false, "Also write outline normals (colour set outlineNormal)."},
            {"bake", "b", T::Bool, false, "Write the normals into the mesh instead of adding a modifier."},
        },
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            g.evaluate();
            std::vector<std::string> names = a.objects();
            if (names.empty())
                for (NodeId id : g.selection())
                    names.push_back(g.node(id)->path());
            if (names.empty())
                throw CommandError("proxyNormals: select meshes");
            Node* from = a.get<std::string>("from").empty() ? nullptr : &proxyMeshArg(g, a.get<std::string>("from"), "proxyNormals");
            int64_t source = 0;
            if (const std::string s = a.get<std::string>("source", "hull"); s != "hull")
                source = std::find(kSources.begin(), kSources.end(), s) - kSources.begin();
            if (from)
                source = int64_t(geo::ProxySource::Mesh);
            if (source == int64_t(geo::ProxySource::Mesh) && !from)
                throw CommandError("proxyNormals: source mesh needs from");
            UndoChunk chunk("Proxy Normals");
            json out = json::array();
            for (const std::string& name : names)
            {
                Node& mesh = proxyMeshArg(g, name, "proxyNormals");
                if (from && from->id() == mesh.id())
                    continue;
                const json params = {{"source", source},
                                     {"smoothness", a.get<double>("smoothness", 0.0)},
                                     {"mix", a.get<double>("mix", 1.0)},
                                     {"weightSet", a.get<std::string>("weightSet")},
                                     {"outlineNormals", a.get<bool>("outline", false)}};
                if (!a.get<bool>("bake", false))
                {
                    Node& mod = *g.node(modifiers::add(g, mesh.id(), "proxyNormals", params));
                    if (from)
                        connectProxySource(g, mod, *from);
                    out.push_back(mod.path());
                    continue;
                }
                PlugRef base = modifiers::editPlug(g, mesh.id());
                g.evaluate();
                MeshPtr current = std::get<MeshPtr>(g.storedValue(base));
                if (!current)
                    continue;
                geo::Mesh m = *current;
                geo::ProxyNormalOptions o;
                o.source = geo::ProxySource(source);
                o.smoothness = a.get<double>("smoothness", 0.0);
                o.mix = a.get<double>("mix", 1.0);
                o.weightSet = a.get<std::string>("weightSet");
                MeshPtr fromMesh;
                if (from)
                {
                    fromMesh = from->as<MeshPtr>(MeshNode::kOutMesh);
                    o.mesh = fromMesh.get();
                    o.meshToTarget = glm::inverse(mesh.as<glm::dmat4>(Transform::kWorldMatrix)) * from->as<glm::dmat4>(Transform::kWorldMatrix);
                }
                geo::applyProxyNormals(m, o);
                if (a.get<bool>("outline", false))
                    geo::writeOutlineNormals(m);
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
                out.push_back(mesh.path());
            }
            return out;
        },
    });

    ops::registerCommand({
        .name = "proxyNormalsSource",
        .doc = "Take the proxy normals of proxyNormals modifiers from a mesh: connects its mesh and world matrix and sets their "
               "source to mesh.",
        .positionalDoc = "modifiers..., source",
        .run = [](const Args& a) -> json {
            auto objs = a.objects();
            if (objs.size() < 2)
                throw CommandError("proxyNormalsSource: give the modifiers, then the source mesh");
            Graph& g = Graph::current();
            Node& source = proxyMeshArg(g, objs.back(), "proxyNormalsSource");
            UndoChunk chunk("Proxy Normals Source");
            for (size_t i = 0; i + 1 < objs.size(); ++i)
            {
                Node* mod = g.find(objs[i]);
                if (!mod || mod->type().name != "proxyNormalsModifier")
                    throw CommandError("proxyNormalsSource: " + objs[i] + " is not a proxyNormals modifier");
                connectProxySource(g, *mod, source);
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "outlineMesh",
        .doc = "Inverted Hull Outline: a live outline mesh under each mesh, its copy pushed out along smooth normals with the faces "
               "inside out and an unlit material, for toon and anime lines that export to any engine. Returns the outline meshes.",
        .positionalDoc = "meshes...",
        .flags = {
            {"width", "w", T::Float, 0.25, "Line width, cm.", {}, {}, 0.0},
            {"color", "c", T::Vec3, json::array({0.02, 0.02, 0.03}), "Linear line colour."},
            {"weightSet", "ws", T::String, "", "Colour set whose red scales the width."},
            {"fromSurface", "fs", T::Float, 0.0, "0 draws every line in color. 1 draws each material's line in its own base colour, "
                                                 "darkened by darken, as anime outlines often are.", {}, {}, 0.0, 1.0},
            {"darken", "dk", T::Float, 0.35, "fromSurface: what the base colour is multiplied by.", {}, {}, 0.0, 1.0},
        },
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            g.evaluate();
            std::vector<std::string> names = a.objects();
            if (names.empty())
                for (NodeId id : g.selection())
                    names.push_back(g.node(id)->path());
            if (names.empty())
                throw CommandError("outlineMesh: select meshes");
            UndoChunk chunk("Inverted Hull Outline");
            const json color = a.has("color") ? a.flags["color"] : json::array({0.02, 0.02, 0.03});
            const std::string material = "M_Outline";
            // A hull material: unlit, culling its front faces' backs, and left out of Ink, whose lines would ring the hull.
            const auto hullMaterial = [&](const std::string& name, const json& base) {
                if (materials::find(g, name))
                    return;
                ops::execute("createMaterial", {{"args", {name}}, {"baseColor", base}, {"shadingModel", "unlit"}});
                Node* m = materials::find(g, name);
                g.setValue({m->id(), m->type().attrIndex("cullBackFaces"), -1}, true);
                g.setValue({m->id(), m->type().attrIndex("inkLines"), -1}, false);
            };
            hullMaterial(material, color);
            const double fromSurface = std::clamp(a.get<double>("fromSurface", 0.0), 0.0, 1.0);
            const double darken = std::clamp(a.get<double>("darken", 0.35), 0.0, 1.0);
            json out = json::array();
            for (const std::string& name : names)
            {
                Node& mesh = proxyMeshArg(g, name, "outlineMesh");
                Node* outline = g.createNode(*types::find("mesh"), mesh.name() + "Outline", mesh.id(), true);
                // Wired by hand: a mesh fed straight from another mesh would be taken for its instance.
                Node* mod = g.createNode(*types::find("outlineModifier"), {}, kNoNode, true);
                g.setValue({mod->id(), proxyAttr(*mod, "width"), -1}, a.get<double>("width", 0.25));
                g.setValue({mod->id(), proxyAttr(*mod, "weightSet"), -1}, a.get<std::string>("weightSet"));
                g.connect({mesh.id(), MeshNode::kOutMesh, -1}, {mod->id(), proxyAttr(*mod, "inMesh"), -1});
                g.connect({mod->id(), proxyAttr(*mod, "outMesh"), -1}, {outline->id(), MeshNode::kInMesh, -1});
                ops::execute("assignMaterial", {{"args", {material, outline->path()}}});
                if (fromSurface > 0.0)
                    surfaceHullMaterials(g, mesh, *outline, color, fromSurface, darken, hullMaterial);
                out.push_back(outline->path());
            }
            return out;
        },
    });

    ops::registerCommand({
        .name = "outlineNormals",
        .doc = "Write smooth normals that never split at hard edges or seams into a data colour set (rgb = n * 0.5 + 0.5, object "
               "space), for inverted hull outlines that stay closed. LilaLink's MF_LilaOutline reads it.",
        .positionalDoc = "meshes...",
        .flags = {{"colorSet", "cs", T::String, std::string(geo::kOutlineNormalSet), "Colour set to write."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            g.evaluate();
            std::vector<std::string> names = a.objects();
            if (names.empty())
                for (NodeId id : g.selection())
                    names.push_back(g.node(id)->path());
            if (names.empty())
                throw CommandError("outlineNormals: select meshes");
            UndoChunk chunk("Outline Normals");
            json out = json::array();
            for (const std::string& name : names)
            {
                Node& mesh = proxyMeshArg(g, name, "outlineNormals");
                PlugRef base = modifiers::editPlug(g, mesh.id());
                g.evaluate();
                MeshPtr current = std::get<MeshPtr>(g.storedValue(base));
                if (!current)
                    continue;
                geo::Mesh m = *current;
                geo::writeOutlineNormals(m, a.get<std::string>("colorSet", std::string(geo::kOutlineNormalSet)));
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
                out.push_back(mesh.path());
            }
            return out;
        },
    });
}
} // namespace lila::scene
