#include "ui/ViewportWidgetDetail.h"
#include "core/Release.h"

#include "scene/LightingChannels.h"
#include "scene/MeshPaging.h"
#include "scene/NodeBounds.h"
#include "scene/ObjectDisplay.h"
#include "scene/Pieces.h"
#include "scene/SceneIndex.h"
#include "ui/HeightfieldDisplay.h"
#include "ui/VolumeDisplay.h"

#include "core/Progress.h"
#include "ui/ViewportTool.h"

#include <QCoreApplication>
#include <QTimer>

#include <glm/gtc/matrix_transform.hpp>

#include <thread>

namespace lila::ui
{
using namespace viewportDetail;

namespace
{
/** Everything outside a mesh node that its draw depends on, read once per frame. */
struct MeshSettings
{
    bool render = false; // a render view: shaded, no wire, highlight, isolation or preselection
    heightfieldDisplay::Settings terrain; // terrains drawn from their heights, and how
    bool wireframe = false, wireOnShaded = false, showMaterials = false, smoothSubdivisions = false, inherit = false, maskShown = true, collisionShown = true;
    bool collisionWire = false; // collision meshes draw as wire in their own colour
    glm::vec4 collisionColor{0.0f};
    bool modifierEdges = false; // component editing draws the modifiers' added edges, faintly
    bool randomColors = false;
    viewportDisplay::RandomPalette randomPalette = viewportDisplay::RandomPalette::Contrast;
    int randomSeed = 0;
    bool randomByInstance = false;
    render::VertexColorMode vertexColors = render::VertexColorMode::Off;
    render::ColorChannel colorChannel = render::ColorChannel::Rgb;
    glm::vec4 componentWire{0.0f};
    float componentWireWidth = 1.0f;
    uint64_t isolation = 0, materials = 0, epoch = 0, structure = 0;

    bool operator==(const MeshSettings&) const = default;
};

/** One mesh node's draws as its last rebuild made them, before this frame's selection and snap highlights. */
struct MeshEntry
{
    const scene::Node* node = nullptr;
    scene::NodeId id = scene::kNoNode;
    uint64_t pass = 0; // node->evaluatedPass() when built; 0 rebuilds on the next frame
    uint64_t settings = 0;
    bool hilite = false;
    bool collision = false; // named as collision, as of the last frame
    std::vector<render::MeshDraw> draws; // empty when the node draws nothing
    /** Per draw: the edges a modifier added, drawn darker and without selection highlights. */
    std::vector<uint8_t> modifierWire;
    /** A modified mesh built without its cage wire, which nothing showed: built once it is selected. */
    bool wireDeferred = false;
    scene::MeshPtr shown;
    glm::dmat4 world{1.0};
    scene::NodeId arrayed = scene::kNoNode;
    /** Set instead of draws when the node is a terrain on the heightfield draw path, with the paint layers it was built from. */
    std::optional<render::HeightfieldDraw> heightfield;
    std::string layers;
    /** Drawn from the mesh's stored stand-in (far away), not the mesh. */
    bool proxy = false;
};

/**
 * Modifier-added edges are drawn at this fraction of the linear wire colour the mesh would otherwise get. Other selected
 * objects keep their full colour: theirs is already a step down from the lead, and any darker matches a lit surface.
 */
constexpr float kModifierWireShade = 0.7f;

/** The edges of a cube from 0 to 1. */
std::shared_ptr<const render::RenderMesh> unitBoxWire()
{
    static const std::shared_ptr<const render::RenderMesh> box = [] {
        auto m = std::make_shared<render::RenderMesh>();
        for (int axis = 0; axis < 3; ++axis)
            for (int k = 0; k < 4; ++k)
            {
                glm::vec3 a(0.0f);
                a[(axis + 1) % 3] = float(k & 1);
                a[(axis + 2) % 3] = float(k >> 1);
                glm::vec3 b = a;
                b[axis] = 1.0f;
                m->edgePoints.push_back(a);
                m->edgePoints.push_back(b);
            }
        m->boundsMax = glm::vec3(1.0f);
        return m;
    }();
    return box;
}

/** A box from lo to hi (object space) as wire, at the node and its array copies. */
render::MeshDraw boxDraw(const scene::Graph& g, const scene::Node& n, const glm::dvec3& lo, const glm::dvec3& hi, float drawOffset)
{
    render::MeshDraw b;
    b.mesh = unitBoxWire();
    const glm::dvec3 size = glm::max(hi - lo, glm::dvec3(1e-6));
    const glm::dmat4 box = glm::translate(glm::dmat4(1.0), lo) * glm::scale(glm::dmat4(1.0), size);
    b.world = shownWorld(n) * box;
    b.node = uint64_t(n.id());
    b.drawOffset = drawOffset;
    b.flags = render::DrawWire | render::DrawWireDepth;
    b.wireColor = layerLineColor(g, n.id(), glm::vec4(0.0f));
    if (const auto copies = arrayPlacements(g, n.id(), n.as<glm::dmat4>(scene::Transform::kWorldMatrix)))
    {
        auto placed = std::make_shared<std::vector<glm::mat4>>();
        for (const glm::mat4& c : *copies)
            placed->push_back(glm::mat4(glm::inverse(box) * glm::dmat4(c) * box));
        b.instances = std::move(placed);
    }
    return b;
}

/** The bounding box of a node's mesh as wire, at the node and its array copies. */
render::MeshDraw boxDraw(const scene::Graph& g, const scene::Node& n, const render::RenderMesh& mesh, float drawOffset)
{
    return boxDraw(g, n, glm::dvec3(mesh.boundsMin), glm::dvec3(mesh.boundsMax), drawOffset);
}

/**
 * Once: redraw when a paged mesh lands, and every couple of seconds drop meshes read in long ago while over budget.
 * Never while a modal operation runs, which may hold meshes it read.
 */
void ensurePagingHooks()
{
    static bool done = false;
    if (std::exchange(done, true) || !QCoreApplication::instance())
        return;
    scene::paging::addListener([] { viewportTools::requestRedraw(); });
    // Landing meshes arrive with their render copies built on the reader thread, so the frame that shows them is cheap.
    scene::paging::setReadHooks([](const scene::MeshPtr& m) { return buildRenderMeshDetached(m, true); },
                                [](const scene::MeshPtr& m, const std::shared_ptr<void>& built) { adoptRenderMesh(m, built); });
    auto* timer = new QTimer(QCoreApplication::instance());
    timer->setInterval(2000);
    QObject::connect(timer, &QTimer::timeout, [] {
        if (progress::modal())
            return;
        scene::paging::trim(scene::Graph::current());
        // Over budget, views let go of their off-screen meshes as they draw, for the next trim to drop.
        if (scene::paging::overBudget())
            viewportTools::requestRedraw();
    });
    timer->start();
}

/** What paged meshes need from the view: its frustum, eye and pixels per unit at unit distance. */
struct PagingView
{
    std::array<glm::dvec4, 5> planes;
    glm::dvec3 eye{0.0};
    double focal = 1.0;
    bool ortho = false;
    double minPixels = 2.0;
    double proxyPixels = 250.0;

    PagingView(const render::FrameState& s, int heightPx)
    {
        const glm::dmat4 m = s.proj * s.view;
        auto row = [&](int r) { return glm::dvec4(m[0][r], m[1][r], m[2][r], m[3][r]); };
        planes = {row(3) + row(0), row(3) - row(0), row(3) + row(1), row(3) - row(1), row(3) - row(2)};
        for (glm::dvec4& p : planes)
            if (const double len = glm::length(glm::dvec3(p)); len > 0.0)
                p /= len;
        eye = glm::dvec3(glm::inverse(s.view)[3]);
        ortho = s.proj[3][3] == 1.0;
        // Vulkan's projection flips Y, so [1][1] is negative.
        focal = std::abs(s.proj[1][1]) * 0.5 * double(std::max(heightPx, 1));
        minPixels = PrefStore::get().value<double>("general", "/viewport/streamMinPixels", 2.0);
        proxyPixels = PrefStore::get().value<double>("general", "/viewport/proxyPixels", 250.0);
    }

    /** How many pixels across a sphere shows, 0 when it is off screen. */
    double pixels(const glm::dvec3& c, double r) const
    {
        for (const glm::dvec4& p : planes)
            if (glm::dot(glm::dvec3(p), c) + p.w < -r)
                return 0.0;
        const double dist = ortho ? 1.0 : glm::length(c - eye) - r;
        return dist <= 1e-6 ? 1e12 : 2.0 * r * focal / dist;
    }
};

/** How many pixels across a paged mesh shows, by its stored bounds: 0 off screen, huge without bounds. */
double recordPixels(const scene::Node& n, const scene::paging::PagedMesh& rec, const PagingView& view)
{
    const auto bounds = rec.bounds();
    if (!bounds)
        return 1e12;
    const glm::dmat4 world = shownWorld(n);
    const glm::dvec3 lo = bounds->first, hi = bounds->second;
    const glm::dvec3 c = glm::dvec3(world * glm::dvec4((lo + hi) * 0.5, 1.0));
    const double scale = std::sqrt(std::max({glm::dot(glm::dvec3(world[0]), glm::dvec3(world[0])), glm::dot(glm::dvec3(world[1]), glm::dvec3(world[1])),
                                             glm::dot(glm::dvec3(world[2]), glm::dvec3(world[2]))}));
    return view.pixels(c, glm::length(hi - lo) * 0.5 * scale);
}

/**
 * A mesh node whose mesh is still on disk: its bounding box while it is read in, nothing when it is off screen or too
 * small to see. Returns how many pixels it shows across, to order the reads; 0 for none wanted, a huge value when the
 * file gave no bounds to judge by.
 */
double pagedEntry(MeshEntry& e, const scene::Graph& g, const scene::Node& n, const scene::sceneIndex::Hierarchy& hierarchy,
                  const scene::isolation::Set* iso, const PagingView& view)
{
    e.draws.clear();
    e.modifierWire.clear();
    e.shown.reset();
    e.heightfield.reset();
    // Built again as soon as the read lands.
    e.pass = ~uint64_t(0);
    const scene::NodeId id = n.id();
    if (!hierarchy.visible(id) || (iso && !iso->shows(id)))
        return 0.0;
    const scene::paging::PagedPtr rec = scene::paging::record(n, scene::MeshNode::kOutMesh);
    const auto bounds = rec ? rec->bounds() : std::nullopt;
    if (!bounds)
        return 1e12;
    const double px = recordPixels(n, *rec, view);
    if (px < view.minPixels)
        return 0.0;
    e.draws.push_back(boxDraw(g, n, bounds->first, bounds->second, 0.0f));
    e.world = shownWorld(n);
    return px;
}

/** True when a mesh trim could free is off screen, so its draws can let go of it while memory is short. */
bool pagedOffscreen(scene::Graph& g, const scene::Node& n, const MeshEntry& e, const PagingView& view)
{
    // Stored bounds for a paged mesh, the mesh's own for one in memory.
    const geo::Bounds b = scene::objectBounds(g, n.id());
    if (!b.valid())
        return false;
    const glm::dvec3 lo = b.min, hi = b.max;
    const glm::dvec3 c = glm::dvec3(e.world * glm::dvec4((lo + hi) * 0.5, 1.0));
    const double scale = std::sqrt(std::max({glm::dot(glm::dvec3(e.world[0]), glm::dvec3(e.world[0])),
                                             glm::dot(glm::dvec3(e.world[1]), glm::dvec3(e.world[1])),
                                             glm::dot(glm::dvec3(e.world[2]), glm::dvec3(e.world[2]))}));
    return view.pixels(c, glm::length(hi - lo) * 0.5 * scale) < view.minPixels;
}

/** The node's draws under these settings, or none when it is hidden. */
void buildEntry(MeshEntry& e, scene::Graph& g, const MeshSettings& set, const scene::sceneIndex::Hierarchy& hierarchy,
                const scene::isolation::Set* iso, bool hilite, bool selected, const scene::MeshPtr* proxy = nullptr)
{
    const scene::Node& n = *e.node;
    const scene::NodeId id = n.id();
    e.pass = n.evaluatedPass();
    e.proxy = proxy != nullptr;
    // A stand-in draws plainly: no smoothing, partial isolation, instancing or modifier edges.
    if (proxy)
        iso = nullptr;
    e.hilite = hilite;
    e.collision = scene::selectionMask::isCollisionName(n.name());
    e.draws.clear();
    e.modifierWire.clear();
    e.wireDeferred = false;
    e.shown.reset();
    e.heightfield.reset();
    if (!hierarchy.visible(id) || (iso && !iso->shows(id)) || !(e.collision ? set.collisionShown : set.maskShown))
        return;
    using scene::objectDisplay::State;
    const auto applies = [&](State s) { return scene::objectDisplay::source(g, id, s) != scene::kNoNode; };
    if (set.render && applies(State::NoRender))
        return;
    const uint32_t shadows = (applies(State::NoCast) ? uint32_t(render::DrawNoCast) : 0u) | (applies(State::NoReceive) ? uint32_t(render::DrawNoReceive) : 0u);
    const bool boxed = !set.render && !hilite && applies(State::BoundingBox);
    // Component editing works on the mesh, so a terrain being edited draws as one.
    if (set.terrain.drawsHeightfields() && !hilite && !boxed)
        if (std::optional<render::HeightfieldDraw> d = heightfieldDisplay::drawFor(g, id, set.terrain, set.showMaterials))
        {
            e.world = shownWorld(n);
            d->world = e.world;
            d->lightingChannels = scene::lightingChannels::mask(n);
            d->flags = set.wireframe ? render::DrawWire : render::DrawShaded | (set.wireOnShaded ? render::DrawWire : 0u);
            if (const scene::displayLayers::Display layer = scene::displayLayers::display(g, id); layer.color)
                d->wireColor = glm::vec4(viewportDisplay::layerTint(glm::vec3(*layer.color)), 1.0f);
            d->flags |= shadows;
            e.layers = heightfieldDisplay::layersSource(n);
            e.heightfield = std::move(d);
            return;
        }
    const int smooth = proxy ? 0 : int(n.as<int64_t>(scene::MeshNode::kSmoothPreview));
    const scene::MeshPtr& outMesh = proxy ? *proxy : n.as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    scene::MeshPtr shown = smoothedFor(outMesh, smooth);
    std::vector<render::Material> hooked;
    const bool previewed = shown && viewportHooks::hookedMaterials(id, *shown, hooked);
    const bool textured = (set.showMaterials || previewed) && shown;
    const bool tangents = textured && (previewed || needsTangents(*shown));
    // Geometry nodes instances draw each referenced mesh once, instanced, unless something needs the flat mesh's own draw.
    const auto cageWire = set.smoothSubdivisions || proxy ? nullptr : smoothCageFor(outMesh, smooth);
    // Modifiers that add edges (a bevel) get their added edges drawn apart from the mesh's real ones.
    auto part = isolate::masked(iso, id, shown, smooth, tangents, cageWire.get());
    gn::InstanceViewPtr instanced;
    if (smooth == 0 && !previewed && !hilite && !part && !cageWire && !proxy)
        instanced = gn::instanceViewFor(g, id);
    // The flattened output of an instanced result holds only the geometry beside its instances, so its instances
    // draw even where its modifiers added edges (a generator on an empty mesh always does).
    const scene::MeshPtr cage = instanced || proxy || set.render || n.type().isA("lattice") ? nullptr : scene::pieces::wireCage(g, id);
    const bool modified = modifiersAddEdges(cage, outMesh);
    auto rm = instanced ? nullptr : renderMeshFor(shown, tangents, proxy ? scene::kNoNode : id);
    if (!rm && !instanced)
    {
        // A mesh with faces but no render copy yet tries again next frame.
        if (shown && shown->numFaces() > 0)
            e.pass = 0;
        return;
    }
    render::MeshDraw d;
    if (part)
        d.mesh = part->mesh;
    else if (auto wireless = modified ? wirelessMeshFor(shown, tangents) : nullptr)
        d.mesh = std::move(wireless);
    else if (cageWire)
        d.mesh = cageWireMeshFor(*cageWire, tangents);
    else
        d.mesh = std::move(rm);
    if (previewed)
        d.materials = std::move(hooked);
    else if (set.randomColors)
        d.baseColor = viewportDisplay::randomColor(viewportDisplay::randomColorName(g, n, set.randomByInstance), set.randomPalette, set.randomSeed);
    else if (textured && !instanced)
    {
        std::vector<render::Material> materials = drawMaterials(*shown);
        viewportHooks::decorateMaterials(id, *shown, materials);
        d.materials = std::move(materials);
    }
    e.world = shownWorld(n);
    e.shown = shown;
    d.world = e.world;
    d.node = uint64_t(id);
    d.lightingChannels = scene::lightingChannels::mask(n);
    if (!set.render)
        d.drawOffset = scene::drawOffset(n);
    if (set.vertexColors != render::VertexColorMode::Off && shown && !geo::colors::displayed(*shown).empty())
    {
        d.vertexColors = set.vertexColors;
        d.colorChannel = set.colorChannel;
    }
    if (boxed)
    {
        if (const auto whole = renderMeshFor(shown, tangents, id))
            e.draws.push_back(boxDraw(g, n, *whole, d.drawOffset));
        e.arrayed = hierarchy.arrayAbove(id);
        return;
    }
    d.flags = shadows;
    // Lattices are cages to see through, so they only ever draw as wire.
    const bool wireOnly = n.type().isA("lattice");
    const scene::displayLayers::Display layer = scene::displayLayers::display(g, id);
    const bool templated = layer.type == scene::displayLayers::DisplayType::Template;
    // A volume's mesh only bounds the medium the volume pass draws.
    const bool volume = shown && volumeDisplay::isVolumeMesh(*shown);
    const bool collisionWire = e.collision && set.collisionWire;
    if (!set.wireframe && !wireOnly && !templated && !collisionWire && !volume)
        d.flags |= render::DrawShaded;
    const bool showsWire = set.wireframe || set.wireOnShaded || wireOnly || templated || collisionWire;
    if (showsWire || hilite)
        d.flags |= render::DrawWire;
    if ((templated || collisionWire) && !set.wireframe)
        d.flags |= render::DrawWireDepth;
    if (layer.color)
        d.wireColor = glm::vec4(viewportDisplay::layerTint(glm::vec3(*layer.color)), 1.0f);
    else if (templated)
        d.wireColor = kTemplateWireColor;
    else if (collisionWire)
        d.wireColor = set.collisionColor;
    if (hilite)
    {
        if (set.componentWire.a > 0.0f)
            d.wireColor = set.componentWire;
        d.wireWidth = set.componentWireWidth;
    }
    e.arrayed = hierarchy.arrayAbove(id);
    if (e.arrayed != scene::kNoNode)
        d.instances = arrayPlacements(g, id, n.as<glm::dmat4>(scene::Transform::kWorldMatrix));
    if (instanced)
    {
        render::FrameState parts;
        pushInstanceDraws(parts, d, *instanced, textured);
        e.draws = parts.meshes.list();
    }
    else if (!modified)
        e.draws.push_back(std::move(d));
    else if (!(showsWire || selected))
    {
        // Laying the cage onto the result costs seconds on a big generated mesh: wait until something shows the wire.
        e.draws.push_back(std::move(d));
        e.modifierWire.push_back(0);
        e.wireDeferred = true;
    }
    else
    {
        // The cage's edges laid onto the result carry the mesh's wire (component editing draws the cage itself); the
        // edges the modifiers added show only when asked for, darker.
        const ModifierWire wire = modifierWireFor(cage, shown);
        const render::MeshDraw surface = d;
        e.draws.push_back(std::move(d));
        e.modifierWire.push_back(0);
        auto lines = [&](std::shared_ptr<const render::RenderMesh> mesh, uint32_t flags, uint8_t modifierEdges) {
            render::MeshDraw w;
            w.mesh = std::move(mesh);
            w.world = surface.world;
            w.node = surface.node;
            w.instances = surface.instances;
            w.wireColor = surface.wireColor;
            w.wireWidth = surface.wireWidth;
            w.drawOffset = surface.drawOffset;
            // Depth tested against the surface, so the far side's edges stay hidden.
            w.flags = flags | (set.wireframe ? 0u : render::DrawWireDepth);
            e.draws.push_back(std::move(w));
            e.modifierWire.push_back(modifierEdges);
        };
        // The added edges go first so the real ones draw over them where they meet.
        if (set.modifierEdges && wire.added)
            lines(wire.added, render::DrawWire, 1);
        if (!hilite && wire.real)
            lines(wire.real, showsWire ? render::DrawWire : 0u, 0);
    }
}

MeshSettings meshSettings(scene::Graph& g, const ViewportWidget::RenderView* rv, const scene::isolation::Set& iso, uint64_t epoch, double dpr)
{
    MeshSettings set;
    const PrefStore& p = PrefStore::get();
    set.render = rv != nullptr;
    set.terrain = heightfieldDisplay::settings();
    set.wireframe = !rv && p.value<std::string>("general", "/viewport/displayMode", "shaded") == "wireframe";
    set.wireOnShaded = !rv && p.value<bool>("general", "/viewport/wireOnShaded", false);
    set.randomColors = viewportDisplay::randomColors();
    set.randomPalette = viewportDisplay::randomPalette();
    set.randomSeed = viewportDisplay::randomSeed();
    set.randomByInstance = viewportDisplay::randomByInstance();
    set.showMaterials = materialsShown() && !viewportDisplay::defaultMaterial() && !set.randomColors;
    set.smoothSubdivisions = p.value<bool>("general", viewportDisplay::kSmoothSubdivisions, false);
    set.modifierEdges = p.value<bool>("general", viewportDisplay::kModifierEdges, false);
    set.inherit = scene::inheritVisibility();
    set.maskShown = scene::selectionMask::shown(scene::selectionMask::Kind::Mesh);
    set.collisionShown = scene::selectionMask::shown(scene::selectionMask::Kind::Collision);
    set.collisionWire = !rv && viewportDisplay::collisionWireframe();
    set.collisionColor = glm::vec4(viewportDisplay::layerTint(glm::vec3(themeLinear("wireCollision", glm::vec4(1.0f, 0.262f, 0.010f, 1.0f)))), 1.0f);
    set.vertexColors = viewportDisplay::vertexColorMode();
    set.colorChannel = viewportDisplay::colorChannel();
    set.componentWire = componentPalette().wire;
    set.componentWireWidth = viewportDisplay::hairlineWidth(viewportDisplay::componentThickness().edge, dpr);
    set.isolation = rv ? 0 : iso.version;
    set.materials = materialsEpoch();
    set.epoch = epoch;
    set.structure = g.structure();
    return set;
}
} // namespace

namespace
{
/** One draw a frame emits: which entry's which draw, with this frame's highlight flags. */
struct EmittedDraw
{
    uint32_t entry = 0, draw = 0, flags = 0;
    bool snap = false;

    bool operator==(const EmittedDraw&) const = default;
};
} // namespace

struct ViewportWidget::MeshDrawCache
{
    uint64_t structure = 0;
    /** release::finished() when render copies of gone meshes were last swept. */
    uint64_t sweptAt = ~uint64_t(0);
    std::vector<MeshEntry> entries; // parallel to sceneIndex::ofType(g, "mesh")
    MeshSettings settings;
    uint64_t settingsId = 0;
    std::unordered_map<const scene::NodeType*, bool> overridden;
    /** The last frame's draws and what they were made from: handed over again while a frame emits the same. */
    render::DrawList emitted;
    std::vector<EmittedDraw> emittedFrom;
    glm::vec4 emittedSnapColor{0.0f};
    /** The view and paging state the paged entries' boxes were judged for; they are judged again when either changes. */
    glm::dmat4 pagedView{0.0}, pagedProj{0.0};
    uint64_t pagedVersion = ~uint64_t(0), pagedStructure = 0;
};

void ViewportWidget::MeshDrawCacheDelete::operator()(MeshDrawCache* c) const
{
    scene::paging::endRequester(c);
    delete c;
}

namespace
{
/**
 * The meshes this frame rebuilds, their render copies built in parallel up front: after a load or a world build
 * thousands of entries rebuild at once, and building each in the frame's loop takes seconds.
 */
template <class Cache, class Hidden>
void prewarmRebuilds(scene::Graph& g, Cache& cache, const std::vector<scene::Node*>& meshes, const MeshSettings& set,
                     const scene::sceneIndex::Hierarchy& hierarchy, const scene::isolation::Set* iso, const Hidden& lodHidden,
                     const std::unordered_set<scene::NodeId>& hilite)
{
    if (!set.maskShown)
        return;
    std::vector<std::pair<scene::MeshPtr, bool>> wanted, wireless;
    auto want = [&](const scene::MeshPtr& mesh) {
        if (mesh)
            wanted.emplace_back(mesh, set.showMaterials && needsTangents(*mesh));
    };
    for (size_t i = 0; i < meshes.size(); ++i)
    {
        const MeshEntry& e = cache.entries[i];
        const scene::Node& n = *meshes[i];
        const scene::NodeId id = n.id();
        if (e.pass == n.evaluatedPass() && e.settings == cache.settingsId)
            continue;
        auto [over, added] = cache.overridden.try_emplace(&n.type());
        if (added)
            over->second = overridden(n);
        if (over->second)
            continue;
        if (hilite.contains(id) || lodHidden.contains(id) || !hierarchy.visible(id) || (iso && !iso->shows(id)) ||
            n.as<int64_t>(scene::MeshNode::kSmoothPreview) != 0)
            continue;
        if (set.terrain.drawsHeightfields() && heightfieldDisplay::heightfieldOf(g, id))
            continue;
        // A mesh still on disk is read in the background (live) or when the frame finds it in view (captures).
        if (scene::paging::pagedOut(n, scene::MeshNode::kOutMesh))
            continue;
        const scene::MeshPtr& outMesh = n.as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
        // An instanced result draws the geometry beside its instances and each referenced mesh.
        if (gn::InstanceViewPtr view = gn::instanceViewFor(g, id))
        {
            want(view->base);
            for (const gn::InstancePart& p : view->parts)
                want(p.mesh);
            continue;
        }
        const scene::MeshPtr cage = set.render || n.type().isA("lattice") ? nullptr : scene::pieces::wireCage(g, id);
        if (modifiersAddEdges(cage, outMesh))
        {
            // Drawn whole, its surface without the modifier's wire.
            want(outMesh);
            wireless.push_back(wanted.back());
        }
        else
            want(outMesh);
    }
    prewarmRenderMeshes(wanted);
    prewarmWirelessMeshes(wireless);
}
} // namespace

void ViewportWidget::drawMeshNodes(render::FrameState& s, const RenderView* rv, const std::unordered_set<scene::NodeId>& lodHidden,
                                   const std::unordered_set<scene::NodeId>& underSelection, bool highlight,
                                   std::vector<displayAids::MeshEntry>* aids)
{
    LILA_ZONE();
    scene::Graph& g = scene::Graph::current();
    if (!mMeshDraws)
        mMeshDraws.reset(new MeshDrawCache());
    MeshDrawCache& c = *mMeshDraws;
    const std::vector<scene::Node*>* meshList = nullptr;
    const scene::sceneIndex::Hierarchy* hierarchyOf = nullptr;
    MeshSettings set = meshSettings(g, rv, mIsolation, mDisplayEpoch, devicePixelRatioF());
    if (mCapture && mCapture->wireframe)
        set.wireframe = *mCapture->wireframe;
    if (mCapture && mCapture->wireOnShaded)
        set.wireOnShaded = *mCapture->wireOnShaded;
    // A capture builds its own draws, so the live view's cache is left as it is.
    const bool live = !rv && !mCapture;
    {
        LILA_ZONE_N("drawMeshNodes index");
        meshList = &scene::sceneIndex::ofType(g, "mesh");
        hierarchyOf = &scene::sceneIndex::hierarchy(g, set.inherit);
    }
    const std::vector<scene::Node*>& meshes = *meshList;
    const scene::sceneIndex::Hierarchy& hierarchy = *hierarchyOf;
    const scene::isolation::Set* iso = rv ? nullptr : &mIsolation;

    // A render view draws its own way and keeps nothing.
    MeshDrawCache scratch;
    MeshDrawCache& cache = live ? c : scratch;
    if (live && !(set == c.settings))
    {
        c.settings = set;
        ++c.settingsId;
        c.overridden.clear();
    }
    if (cache.structure != g.structure())
    {
        LILA_ZONE_N("drawMeshNodes entries");
        // Keep the entries of nodes that are still there; new nodes start empty.
        std::unordered_map<scene::NodeId, MeshEntry> old;
        for (MeshEntry& e : cache.entries)
            old.emplace(e.id, std::move(e));
        cache.entries.assign(meshes.size(), {});
        for (size_t i = 0; i < meshes.size(); ++i)
            if (auto it = old.find(meshes[i]->id()); it != old.end() && it->second.node == meshes[i])
            {
                cache.entries[i] = std::move(it->second);
                old.erase(it);
            }
            else
            {
                cache.entries[i].node = meshes[i];
                cache.entries[i].id = meshes[i]->id();
            }
        cache.structure = g.structure();
        cache.sweptAt = ~uint64_t(0);
        // A replaced scene leaves thousands of entries holding its draws: freed off the frame.
        if (constexpr size_t kOnItsOwn = 64; old.size() >= kOnItsOwn)
        {
            std::vector<MeshEntry> dropped;
            dropped.reserve(old.size());
            for (auto& [id, e] : old)
                dropped.push_back(std::move(e));
            release::laterEach(std::move(dropped));
        }
    }

    // Meshes die when the releaser frees what held them, long after the frame that let go of them.
    if (live && release::finished() != cache.sweptAt)
    {
        cache.sweptAt = release::finished();
        dropExpiredRenderMeshes();
    }

    std::unordered_set<scene::NodeId> hilite;
    const bool componentMode = scene::components::mode() != scene::ComponentMode::Object;
    if (!rv && componentMode && (!mCapture || mCapture->components))
        for (scene::NodeId id : hilited(mIsolation))
            hilite.insert(id);
    std::unordered_set<scene::NodeId> selected;
    if (highlight)
    {
        const std::vector<scene::NodeId> lit = componentMode ? scene::components::wholeObjects() : g.selection();
        selected.insert(lit.begin(), lit.end());
    }
    const viewportDisplay::SelectionOrderColors order = viewportDisplay::selectionOrderColors(g);
    const glm::vec4 snapColor = themeLinear("wireSnapSurface", kSnapSurfaceWireColor);
    const std::vector<scene::NodeId> snaps = live ? surfaceSnap::surfaces() : std::vector<scene::NodeId>();
    const ViewportTool* tool = live ? viewportTools::active() : nullptr;
    std::vector<EmittedDraw> from;
    from.reserve(meshes.size());
    bool rebuilt = false;
    const scene::NodeId pickHover = live ? viewportTools::hoverHighlight() : scene::kNoNode;
    const bool preselecting = live && mPreselect.mode == scene::ComponentMode::Object && !componentMode && mPreselect.node != scene::kNoNode;

    prewarmRebuilds(g, cache, meshes, set, hierarchy, iso, lodHidden, hilite);
    const PagingView pagingView(s, rv ? rv->height : pixelSize().height());
    const bool pagingTight = live && scene::paging::overBudget();
    // Paged entries are judged again only when the view, the scene or a landed read changes what they show.
    const bool pagingFresh = !live || s.view != cache.pagedView || s.proj != cache.pagedProj || scene::paging::version() != cache.pagedVersion ||
                             g.structure() != cache.pagedStructure;
    if (live)
    {
        ensurePagingHooks();
        cache.pagedView = s.view;
        cache.pagedProj = s.proj;
        cache.pagedVersion = scene::paging::version();
        cache.pagedStructure = g.structure();
    }
    std::vector<std::pair<double, const scene::Node*>> pagedWanted, pagedProxies;
    for (size_t i = 0; i < meshes.size(); ++i)
    {
        MeshEntry& e = cache.entries[i];
        const scene::Node& n = *meshes[i];
        const scene::NodeId id = n.id();
        auto [over, added] = cache.overridden.try_emplace(&n.type());
        if (added)
            over->second = overridden(n);
        if (over->second || lodHidden.contains(id) || viewportHooks::hiddenInView(id))
            continue;
        // A rename evaluates nothing, so one that makes or unmakes collision forces the rebuild here.
        if (const bool collision = scene::selectionMask::isCollisionName(n.name()); collision != e.collision)
        {
            e.collision = collision;
            e.pass = e.settings = 0;
        }
        if (e.collision && !set.collisionShown)
            continue;
        const bool hot = hilite.contains(id);
        // Live views read meshes still on disk in the background; captures and renders read them now.
        const bool pagedOut = !hot && scene::paging::pagedOut(n, scene::MeshNode::kOutMesh);
        if (!live && pagedOut && pagedEntry(e, g, n, hierarchy, iso, pagingView) <= 0.0)
            continue; // off a capture's view: stays on disk
        // Far away, a paged mesh draws its stored stand-in, read on its own; up close the mesh itself.
        const scene::paging::PagedPtr rec = live && !hot ? scene::paging::record(n, scene::MeshNode::kOutMesh) : nullptr;
        const double recPx = rec && rec->proxy ? recordPixels(n, *rec, pagingView) : -1.0;
        const bool far = recPx >= 0.0 && recPx < pagingView.proxyPixels * (e.proxy ? 1.25 : 1.0);
        const scene::MeshPtr proxy = far ? scene::paging::proxyMesh(n, scene::MeshNode::kOutMesh) : nullptr;
        if (far && !proxy && recPx >= pagingView.minPixels && pagingFresh)
            pagedProxies.emplace_back(recPx, &n);
        if (proxy)
        {
            if (!e.proxy || e.shown != proxy || e.settings != cache.settingsId || e.hilite)
            {
                buildEntry(e, g, set, hierarchy, iso, false, selected.contains(id), &proxy);
                e.settings = cache.settingsId;
                e.pass = ~uint64_t(0);
                rebuilt = true;
            }
        }
        else if (live && pagedOut)
        {
            if (pagingFresh || e.pass != ~uint64_t(0))
            {
                rebuilt = true;
                if (const double px = pagedEntry(e, g, n, hierarchy, iso, pagingView); px > 0.0 && !far)
                    pagedWanted.emplace_back(px, &n);
            }
        }
        else if (live && pagingTight && !hot && !selected.contains(id) && (e.shown || e.pass == ~uint64_t(0)) &&
                 scene::paging::mayPage(g, n) && pagedOffscreen(g, n, e, pagingView))
        {
            // Memory is short: an off-screen paged mesh lets go of its draws so trim can drop it, and stays let go
            // (not rebuilt) while it is off screen.
            e.draws.clear();
            e.modifierWire.clear();
            e.shown.reset();
            e.pass = ~uint64_t(0);
            continue;
        }
        else if (e.pass != n.evaluatedPass() || e.settings != cache.settingsId || e.hilite != hot || !live ||
            (e.heightfield && e.layers != heightfieldDisplay::layersSource(n)) || (e.wireDeferred && selected.contains(id)))
        {
            LILA_ZONE_N("buildFrame rebuild mesh node");
            buildEntry(e, g, set, hierarchy, iso, hot, selected.contains(id));
            e.settings = cache.settingsId;
            rebuilt = true;
        }
        if (live && e.shown && !e.proxy)
            scene::paging::touch(n);
        if (e.draws.empty() && !e.heightfield)
            continue;
        if (aids && !e.heightfield)
            aids->push_back({e.shown, e.world, {}, e.node && e.node->type().isA("lattice")});
        uint32_t flags = 0;
        if (id == pickHover)
            flags = render::DrawPreselect;
        else if (selected.contains(id) && (!tool || tool->showsSelection(id)))
            flags = !componentMode && order.other(id) ? render::DrawSelected | render::DrawSelectedOther : render::DrawSelected;
        else if (selected.contains(id) && tool && tool->dimsSelection(id))
            flags = render::DrawUnderSelected;
        else if (preselecting && (mPreselect.node == id || (e.arrayed != scene::kNoNode && preselectedArray(g, id, mPreselect.node))))
            flags = render::DrawPreselect;
        else if (!componentMode && underSelection.contains(id))
            flags = render::DrawUnderSelected;
        if (e.heightfield)
        {
            s.heightfields.emplace_back(*e.heightfield).flags |= flags;
            continue;
        }
        const bool snap = !snaps.empty() && std::ranges::find(snaps, id) != snaps.end();
        // Modifier edges show only on the selection; entries keep them so selecting needs no rebuild.
        const bool modifierEdgesShown = hot || selected.contains(id);
        for (uint32_t k = 0; k < e.draws.size(); ++k)
            if (modifierEdgesShown || k >= e.modifierWire.size() || !e.modifierWire[k])
                from.push_back({uint32_t(i), k, flags, snap});
    }

    // A fresh look replaces what this view asked for before: reads it no longer wants are dropped unread.
    if (live && pagingFresh)
    {
        scene::paging::beginRequestRound(&c);
        for (const auto& [px, node] : pagedWanted)
            scene::paging::requestAsync(g, *node, scene::MeshNode::kOutMesh, px, &c);
        for (const auto& [px, node] : pagedProxies)
            scene::paging::requestProxyAsync(g, *node, scene::MeshNode::kOutMesh, px, &c);
    }

    // The same draws as last frame: hand its list over rather than copying every draw again.
    const bool share = live && s.meshes.empty();
    if (share && !rebuilt && from == c.emittedFrom && snapColor == c.emittedSnapColor)
    {
        s.meshes = c.emitted;
        return;
    }
    std::vector<render::MeshDraw> out;
    out.reserve(from.size());
    for (const EmittedDraw& f : from)
    {
        const MeshEntry& e = cache.entries[f.entry];
        render::MeshDraw& d = out.emplace_back(e.draws[f.draw]);
        if (f.draw < e.modifierWire.size() && e.modifierWire[f.draw])
        {
            // A mesh being edited is selected, so its modifier edges look as they do on the selected object.
            const glm::vec4 base = e.hilite                        ? s.wireSelected
                                   : (f.flags & render::DrawSelected) ? ((f.flags & render::DrawSelectedOther) ? s.wireSelectedOther : s.wireSelected)
                                   : (f.flags & render::DrawPreselect)     ? s.wirePreselect
                                   : (f.flags & render::DrawUnderSelected) ? s.wireUnderSelected
                                   : d.wireColor.a > 0.0f                  ? d.wireColor
                                                                           : s.wireDefault;
            const float shade = !e.hilite && (f.flags & render::DrawSelectedOther) ? 1.0f : kModifierWireShade;
            d.wireColor = glm::vec4(glm::vec3(base) * shade, 1.0f);
            continue;
        }
        d.flags |= f.flags;
        if (f.snap)
        {
            d.flags |= render::DrawWire;
            if (!e.hilite || set.componentWire.a <= 0.0f)
                d.wireColor = snapColor;
        }
    }
    if (!share)
    {
        std::vector<render::MeshDraw>& all = s.meshes.edit();
        all.insert(all.end(), std::make_move_iterator(out.begin()), std::make_move_iterator(out.end()));
        return;
    }
    c.emitted = render::DrawList(std::move(out));
    c.emittedFrom = std::move(from);
    c.emittedSnapColor = snapColor;
    s.meshes = c.emitted;
}
} // namespace lila::ui
