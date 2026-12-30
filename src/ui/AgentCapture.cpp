#include "ui/AgentCapture.h"
#include "scene/MeshPaging.h"
#include "scene/NodeBounds.h"

#include "ui/CurveUi.h"

#include "ops/Command.h"
#include "core/Log.h"
#include "core/PrefStore.h"
#include "core/Profile.h"
#include "geo/ColorSets.h"
#include "geo/Mesh.h"
#include "ui/InkStrokes.h"
#include "scene/Ink.h"
#include "ops/Undo.h"
#include "geo/InkStrokes.h"
#include "geo/Bvh.h"
#include "gn/Gn.h"
#include "slots/Slots.h"
#include "mcp/McpServer.h"
#include "render/Renderer.h"
#include "scene/Components.h"
#include "scene/Camera.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/Pieces.h"
#include "scene/Transform.h"
#include "ui/Camera.h"
#include "ui/DebugDrawUi.h"
#include "ui/DrawOverrides.h"
#include "ui/HeightfieldDisplay.h"
#include "ui/Environments.h"
#include "ui/ImagePlaneUi.h"
#include "ui/PointCloudDisplay.h"
#include "ui/SplatDisplay.h"
#include "ui/ViewportTool.h"
#include "ui/ViewInfo.h"
#include "scene/Georef.h"
#include "ui/ViewportHud.h"
#include "ui/DroneCamera.h"
#include "ui/FeatureStatus.h"
#include "ui/SurfaceSnap.h"
#include "ui/GizmoMath.h"
#include "ui/MaterialDraw.h"
#include "ui/MeshCache.h"
#include "ui/Overlay.h"
#include "ui/TexLive.h"
#include "ui/TextureCache.h"
#include "ui/Theme.h"
#include "ui/ViewportDisplay.h"
#include "ui/ViewportHooks.h"
#include "ui/ViewOverlays.h"
#include "ui/ViewportRenderers.h"
#include "ui/ViewportWidget.h"
#include "ui/ViewportWidgetDetail.h"
#include "ui/VolumeDisplay.h"

#include <QApplication>
#include <QBuffer>
#include <QPainter>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <cfloat>
#include <stdexcept>
#include <unordered_set>

namespace lila::ui::capture
{
namespace
{
ViewportWidget* activeViewport()
{
    if (!qobject_cast<QApplication*>(QCoreApplication::instance()))
        return nullptr;
    ViewportWidget* visible = nullptr;
    for (QWidget* top : QApplication::topLevelWidgets())
        for (ViewportWidget* v : top->findChildren<ViewportWidget*>())
            if (v->isVisible())
            {
                if (v->hasFocus())
                    return v;
                if (!visible)
                    visible = v;
            }
    return visible;
}

/** Meshes the capture draws: visible ones, or only the selection and its children when isolating, or only objects and theirs. */
std::vector<scene::NodeId> shownMeshes(bool isolate, const std::vector<std::string>& objects = {})
{
    scene::Graph& g = scene::Graph::current();
    std::unordered_set<scene::NodeId> keep;
    if (!objects.empty())
    {
        for (const std::string& name : objects)
            if (scene::Node* n = g.find(name))
            {
                keep.insert(n->id());
                for (scene::NodeId d : g.descendants(n->id()))
                    keep.insert(d);
            }
        if (keep.empty())
            throw std::runtime_error("none of the objects to show exist");
        isolate = true;
    }
    else if (isolate)
        for (scene::NodeId id : g.selection())
        {
            keep.insert(id);
            for (scene::NodeId d : g.descendants(id))
                keep.insert(d);
        }
    // Isolating with only components selected keeps the meshes they belong to.
    if (isolate && keep.empty())
        for (auto kind : {scene::ComponentMode::Vertex, scene::ComponentMode::Edge, scene::ComponentMode::Face})
            for (auto& [node, ids] : scene::components::selected(kind))
                keep.insert(node);
    std::vector<scene::NodeId> out;
    for (scene::NodeId id : g.nodes())
    {
        scene::Node* n = g.node(id);
        if (!n->type().isA("mesh") || !scene::effectivelyVisible(g, id))
            continue;
        if (isolate && !keep.contains(id))
            continue;
        out.push_back(id);
    }
    return out;
}

struct Box
{
    glm::dvec3 lo{DBL_MAX}, hi{-DBL_MAX};
    bool empty() const { return lo.x > hi.x; }
    void add(const glm::dvec3& p)
    {
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
};

Box worldBounds(const std::vector<scene::NodeId>& nodes, bool selectionOnly)
{
    scene::Graph& g = scene::Graph::current();
    Box box;
    std::unordered_set<scene::NodeId> selected(g.selection().begin(), g.selection().end());
    for (scene::NodeId id : nodes)
    {
        scene::Node* n = g.node(id);
        // A mesh still on disk frames by its stored bounds.
        const bool paged = scene::paging::pagedOut(*n, scene::MeshNode::kOutMesh);
        scene::MeshPtr m = paged ? nullptr : n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
        if (!paged && (!m || m->numPoints() == 0))
            continue;
        glm::dmat4 w = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        const auto& faces = scene::components::selected(id, scene::ComponentMode::Face);
        bool hasComponents = !faces.empty() || !scene::components::selected(id, scene::ComponentMode::Vertex).empty() ||
                             !scene::components::selected(id, scene::ComponentMode::Edge).empty();
        if (selectionOnly && hasComponents)
        {
            scene::MeshPtr cage = scene::modifiers::cage(g, id);
            if (cage)
                for (auto kind : {scene::ComponentMode::Vertex, scene::ComponentMode::Edge, scene::ComponentMode::Face})
                    for (uint32_t p : scene::components::convert(*cage, kind, scene::components::selected(id, kind), scene::ComponentMode::Vertex))
                        if (cage->pointValid(p))
                            box.add(glm::dvec3(w * glm::dvec4(cage->position(p), 1.0)));
            continue;
        }
        if (selectionOnly && !selected.contains(id))
            continue;
        const geo::Bounds b = paged ? scene::objectBounds(g, id) : m->bounds();
        if (!b.valid())
            continue;
        for (int i = 0; i < 8; ++i)
            box.add(glm::dvec3(w * glm::dvec4(i & 1 ? b.max.x : b.min.x, i & 2 ? b.max.y : b.min.y, i & 4 ? b.max.z : b.min.z, 1.0)));
    }
    // What extensions draw without a mesh, such as a Plume domain.
    for (scene::NodeId id : g.nodes())
    {
        scene::Node* n = g.node(id);
        if (!n->type().dag || (selectionOnly && !selected.contains(id)) || !scene::effectivelyVisible(g, id, scene::inheritVisibility()))
            continue;
        const drawOverrides::DrawOverride* ov = drawOverrides::forType(n->type());
        const auto b = ov && ov->bounds ? ov->bounds(*n) : std::nullopt;
        for (int i = 0; b && i < 8; ++i)
            box.add(glm::dvec3(n->as<glm::dmat4>(scene::Transform::kWorldMatrix) *
                               glm::dvec4(i & 1 ? b->second.x : b->first.x, i & 2 ? b->second.y : b->first.y, i & 4 ? b->second.z : b->first.z, 1.0)));
    }
    return box;
}

void addSelection(render::FrameState& s, scene::NodeId id)
{
    scene::Graph& g = scene::Graph::current();
    scene::MeshPtr cage = scene::modifiers::cage(g, id);
    if (!cage)
        return;
    const geo::Mesh& m = *cage;
    glm::dmat4 world = g.node(id)->as<glm::dmat4>(scene::Transform::kWorldMatrix);
    auto wp = [&](uint32_t p) { return glm::dvec3(world * glm::dvec4(m.position(p), 1.0)); };
    const viewportDetail::ComponentPalette palette = viewportDetail::componentPalette();
    const glm::vec4 fill = palette.selectedFill, hot = palette.selected;
    s.selectedEdgeWidth = viewportDisplay::hairlineWidth(viewportDisplay::componentThickness().edgeSelected, 1.0);
    // Like the viewport, only the current component mode's selection; in object mode, all of them.
    const scene::ComponentMode mode = scene::components::mode();
    auto shows = [mode](scene::ComponentMode m) { return mode == scene::ComponentMode::Object || mode == m; };
    for (uint32_t f : scene::components::selected(id, scene::ComponentMode::Face))
    {
        if (!shows(scene::ComponentMode::Face) || !m.faceValid(f))
            continue;
        std::vector<glm::vec3> poly;
        m.forEachFaceCorner(f, [&](geo::Index c) { poly.push_back(wp(m.cornerPoint(c))); });
        for (uint32_t p : scene::componentPick::fillTriangles(m, f))
            s.tris3d.push_back({wp(p), fill});
        for (size_t k = 0; k < poly.size(); ++k)
        {
            s.linesOnTop.push_back({poly[k], hot});
            s.linesOnTop.push_back({poly[(k + 1) % poly.size()], hot});
        }
    }
    for (uint32_t e : scene::components::selected(id, scene::ComponentMode::Edge))
        if (shows(scene::ComponentMode::Edge) && m.edgeValid(e))
        {
            s.selectedEdges.push_back({wp(m.edgePoint(e, 0)), hot});
            s.selectedEdges.push_back({wp(m.edgePoint(e, 1)), hot});
        }
    double tick = std::max(0.2, glm::length(m.bounds().size()) * 0.006);
    for (uint32_t p : scene::components::selected(id, scene::ComponentMode::Vertex))
        if (shows(scene::ComponentMode::Vertex) && m.pointValid(p))
            for (int axis = 0; axis < 3; ++axis)
            {
                glm::dvec3 d(0.0);
                d[axis] = tick;
                s.linesOnTop.push_back({wp(p) - d, hot});
                s.linesOnTop.push_back({wp(p) + d, hot});
            }
}

/** The HUD readouts with the cursor at the view's centre (on the surface there, else the ground), and the Drone Camera banner. */
void drawHud(OverlayPainter& painter, const ViewInfo& view, scene::Graph& g, ViewportWidget* widget)
{
    hud::Context ctx;
    ctx.view = view;
    const QPointF centre(view.width * 0.5, view.height * 0.5);
    if (const std::optional<surfaceSnap::Hit> hit = surfaceSnap::underCursor(centre, view))
    {
        ctx.cursorWorld = hit->position;
        ctx.cursorOnSurface = true;
    }
    else
    {
        glm::dvec3 o, d;
        view.ray(centre, o, d);
        const glm::dvec3 up = scene::georef::sceneZUp() ? glm::dvec3(0, 0, 1) : glm::dvec3(0, 1, 0);
        if (glm::dvec3 ground; gizmo::rayPlane(o, d, glm::dvec3(0.0), up, ground) && glm::dot(ground - o, d) > 0.0)
            ctx.cursorWorld = ground;
    }
    ctx.shownNode = [&g](scene::NodeId id) { return scene::effectivelyVisible(g, id); };
    hud::draw(painter, ctx);
    if (widget)
    {
        drone::draw(painter, widget);
        featureStatus::draw(painter, widget, view.width);
    }
}

/** The viewport's draw overrides (selected last, as it draws them) and extension drawers, into a capture's frame. */
void drawOverlays(render::FrameState& s, const ViewInfo& view, scene::Graph& g)
{
    OverlayPainter painter(s.overlayTris, 1.0);
    auto underSelected = [&](scene::NodeId id) {
        for (scene::NodeId p = g.parent(id); p != scene::kNoNode; p = g.parent(p))
            if (g.isSelected(p))
                return true;
        return false;
    };
    using HL = drawOverrides::Highlight;
    for (int pass = 0; pass < 3; ++pass)
        for (scene::NodeId id : g.nodes())
        {
            scene::Node* n = g.node(id);
            const drawOverrides::DrawOverride* ov = n ? drawOverrides::forType(n->type()) : nullptr;
            if (!ov || !ov->draw || !scene::effectivelyVisible(g, id))
                continue;
            const int rank = g.isSelected(id) ? 2 : underSelected(id) ? 1 : 0;
            if (rank != pass)
                continue;
            drawOverrides::DrawContext dc{.frame = s, .painter = painter, .view = view, .node = *n};
            dc.world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
            dc.highlight = rank == 2 ? HL::Selected : rank == 1 ? HL::UnderSelected : HL::None;
            dc.color = rank == 2 ? themeLinear("wireSelected", glm::vec4(0.25f, 1.0f, 0.4f, 1.0f))
                       : rank == 1 ? themeLinear("wireUnderSelected", glm::vec4(0.1f, 0.5f, 0.2f, 1.0f))
                                   : themeLinear("wireframe", glm::vec4(0.02f, 0.02f, 0.02f, 1.0f));
            ov->draw(dc);
        }
    const std::vector<viewportHooks::Drawer> drawers = viewportHooks::drawers();
    const std::vector<std::string> drawerIds = viewportHooks::drawerIds();
    for (size_t i = 0; i < drawers.size(); ++i)
        if (i >= drawerIds.size() || viewOverlays::drawerShown(drawerIds[i], view.camera))
            drawers[i](s, painter, view);
    s.atlas = overlayAtlas();
}

void applyDisplayPrefs(render::FrameState& s, bool ortho)
{
    const PrefStore& p = PrefStore::get();
    auto bg = p.value("general", "/viewport/background", json::array({0.30, 0.30, 0.30}));
    if (bg.is_array() && bg.size() == 3)
        s.background = {bg[0].get<float>(), bg[1].get<float>(), bg[2].get<float>()};
    s.envPath = environments::resolve(p.value<std::string>("general", "/viewport/env/path", ""));
    s.envRotation = p.value<float>("general", "/viewport/env/rotation", 0.0f);
    s.envIntensity = environments::intensity();
    s.envBackground = p.value<bool>("general", "/viewport/env/background", true) && !ortho;
    s.envBlur = p.value<float>("general", "/viewport/env/blur", 0.6f);
    s.envSaturation = p.value<float>("general", "/viewport/env/saturation", 0.0f);
    s.envLightSaturation = p.value<float>("general", environments::kLightSaturation, 1.0f);
    s.envBackgroundExposure = p.value<float>("general", "/viewport/env/backgroundExposure", 0.25f);
    s.groundShadow = p.value<float>("general", "/viewport/groundShadow", 0.5f);
    s.ambientOcclusion = p.value<bool>("general", "/viewport/ao/enabled", true);
    s.aoRadius = p.value<float>("general", "/viewport/ao/radius", 30.0f);
    s.aoIntensity = p.value<float>("general", "/viewport/ao/intensity", 1.0f);
    s.aoFast = p.value<std::string>("general", "/viewport/ao/mode", "accurate") == "fast";
    s.aoRayTraced = p.value<std::string>("general", "/viewport/ao/mode", "accurate") == "raytraced";
    viewportDisplay::apply(s);
}

Camera cameraFor(const Options& o, double aspect, const Box& subject)
{
    Camera cam;
    cam.zUp = PrefStore::get().value<std::string>("general", "/scene/upAxis", "y") == "z";
    if (!o.lookThrough.empty())
    {
        const scene::Node* n = scene::Graph::current().find(o.lookThrough);
        if (!n || !n->type().isA("camera"))
            throw std::runtime_error("no camera '" + o.lookThrough + "'");
        cam.lookThrough(*n, n->as<glm::dmat4>(scene::Transform::kWorldMatrix));
        cam.overscan = 1.0;
        return cam;
    }
    std::string view = o.view;
    bool fromActive = false;
    if (view == "active")
    {
        if (ViewportWidget* vp = activeViewport())
        {
            cam = vp->camera();
            fromActive = true;
        }
        else
            view = "three-quarter";
    }
    if (view == "side")
        view = "right";
    if (!fromActive)
    {
        if (view == "persp" || view == "three-quarter" || view == "perspective")
        {
            cam.yaw = 35.0;
            cam.pitch = -20.0;
        }
        else if (view == "front" || view == "back" || view == "left" || view == "right" || view == "top" || view == "bottom")
            cam.setView(view);
        else
            throw std::runtime_error("unknown view '" + o.view + "' (active, persp, three-quarter, front, back, left, right, side, top, bottom)");
    }
    if (o.yaw || o.pitch)
    {
        cam.ortho = false;
        if (o.yaw)
            cam.yaw = *o.yaw;
        if (o.pitch)
            cam.pitch = std::clamp(*o.pitch, -89.9, 89.9);
    }
    // A wide gate fit keeps the whole subject in frame at any image aspect.
    cam.filmFit = scene::FilmFit::Fill;
    cam.overscan = 1.0;
    cam.gateAspect.reset();
    // The active view keeps the user's framing unless asked to zoom in on something.
    bool reframe = fromActive ? o.frameSelection || o.isolate || !o.objects.empty() : o.frame;
    if (reframe && !subject.empty())
    {
        glm::dvec3 centre = (subject.lo + subject.hi) * 0.5;
        double radius = std::max(0.5, glm::length(subject.hi - subject.lo) * 0.5);
        if (cam.ortho)
        {
            // Fit the box's extent across the view plane, not its bounding sphere, so silhouettes fill the frame.
            glm::dvec3 r = cam.right(), u = glm::cross(cam.right(), cam.forward());
            double halfW = 0.0, halfH = 0.0;
            for (int i = 0; i < 8; ++i)
            {
                glm::dvec3 c(i & 1 ? subject.hi.x : subject.lo.x, i & 2 ? subject.hi.y : subject.lo.y, i & 4 ? subject.hi.z : subject.lo.z);
                halfW = std::max(halfW, std::abs(glm::dot(c - centre, r)));
                halfH = std::max(halfH, std::abs(glm::dot(c - centre, u)));
            }
            cam.target = centre;
            // View extents scale linearly with orthoWidth; measure them at width 1 and scale to fit.
            cam.orthoWidth = 1.0;
            glm::dvec2 unit = cam.viewExtents(aspect);
            cam.orthoWidth = std::max({halfW / unit.x, halfH / unit.y, 1.0}) * 1.15;
            cam.distance = std::max(10000.0, radius * 4.0);
        }
        else
            cam.frame(centre, radius, aspect);
    }
    cam.nearClip = std::max(0.01, std::min(cam.distance * 0.001, 1.0));
    return cam;
}

/** Asks for every material map the meshes use and waits for the reads, so the picture has its textures on the first call. */
void waitForMaterialMaps(scene::Graph& g, const std::vector<scene::NodeId>& nodes, const render::FrameState& s, int heightPx)
{
    LILA_ZONE();

    for (scene::NodeId id : nodes)
    {
        const scene::Node* n = g.node(id);
        // A mesh still on disk is read only when the capture shows it.
        if (scene::paging::pagedOut(*n, scene::MeshNode::kOutMesh) &&
            scene::paging::pixelsAcross(*n, scene::MeshNode::kOutMesh, s.view, s.proj, heightPx) < 1.0)
            continue;
        if (scene::MeshPtr m = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh))
            drawMaterials(*m);
    }
    // The pieces generators draw instanced (slot items, scattered props) carry their own materials.
    for (const auto& [modifier, geometry] : gn::modifierGeometries())
        if (geometry && geometry->instances)
            for (const gn::GeometryPtr& ref : geometry->instances->references)
                if (ref && ref->mesh)
                    drawMaterials(*ref->mesh);
    for (scene::NodeId id : g.nodes())
        if (const scene::Node* n = g.node(id); n && n->type().isA(slots::kSetType) && scene::effectivelyVisible(g, id))
            for (const slots::DrawBatch& b : slots::drawBatches(g, id))
                drawMaterials(*b.mesh);
    if (!texLive::waitIdle(30000.0))
        log::warn("capture: texture sets still evaluating after 30 s, so captured as they stand");
    if (!textures::waitForLoads(30.0))
        log::warn("capture: material maps still loading after 30 s, so captured without them");
}

std::string viewLabel(const Options& o)
{
    if (!o.lookThrough.empty())
        return o.lookThrough;
    if (o.yaw || o.pitch)
        return std::format("yaw {:.0f} pitch {:.0f}", o.yaw.value_or(35.0), o.pitch.value_or(-20.0));
    return o.view;
}
} // namespace

namespace
{
/** The active viewport, when the capture is of it as it stands: its own camera, everything shown. */
ViewportWidget* drawsAsViewport(const Options& o)
{
    if (o.view != "active" || !o.lookThrough.empty() || o.yaw || o.pitch || o.isolate || o.frameSelection || !o.objects.empty())
        return nullptr;
    return activeViewport();
}

/** The viewport's own meshes, wire and component display at this aspect, with the capture's display mode. */
void captureViewport(render::FrameState& s, ViewportWidget& viewport, const Options& o, double aspect)
{
    ViewportWidget::CaptureLook look;
    look.aspect = aspect;
    if (o.display != "viewport")
    {
        look.wireframe = o.display == "wireframe";
        look.wireOnShaded = o.display == "wireOnShaded";
        look.components = o.display != "shaded";
    }
    look.selection = o.showSelection && o.display != "shaded";
    const bool grid = s.grid;
    const bool ao = s.ambientOcclusion;
    s = viewport.captureFrame(look);
    s.grid = s.grid && grid;
    s.ambientOcclusion = ao;
}
} // namespace

QImage render(const Options& o, Timing* timing, int repeat)
{
    LILA_ZONE();

    render::Renderer& r = render::Renderer::get();
    if (!r.running() && !r.start())
        throw std::runtime_error("the GPU renderer could not start");
    int w = std::clamp(o.width, 16, 4096), h = std::clamp(o.height, 16, 4096);
    double aspect = double(w) / double(h);

    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    std::vector<scene::NodeId> nodes = shownMeshes(o.isolate, o.objects);
    Box subject = worldBounds(nodes, o.frameSelection);
    if (subject.empty())
        subject = worldBounds(nodes, false);
    Camera cam = cameraFor(o, aspect, subject);

    render::FrameState s;
    s.view = cam.view();
    s.proj = cam.proj(aspect);
    s.eye = cam.eye();
    s.zUp = cam.zUp;
    applyDisplayPrefs(s, cam.ortho);
    s.grid = o.grid && !cam.ortho;
    if (o.ambientOcclusion)
        s.ambientOcclusion = *o.ambientOcclusion;
    // Looking through a camera takes its lens: depth of field, flare shape, physical exposure and its own post process.
    if (!o.lookThrough.empty())
        if (const scene::Node* n = scene::Graph::current().find(o.lookThrough); n && n->type().isA("camera"))
            viewportDisplay::applyLens(s, scene::camera::lens(*n));

    const bool randomColors = viewportDisplay::randomColors();
    bool showMaterials = materialsShown() && !viewportDisplay::defaultMaterial() && !randomColors;
    if (showMaterials)
        waitForMaterialMaps(g, nodes, s, h);
    const heightfieldDisplay::Settings terrain = heightfieldDisplay::settings();
    if (terrain.drawsHeightfields() && showMaterials)
    {
        // The paint layers' maps load like material maps: ask for them all, then wait.
        int pending = 0;
        for (scene::NodeId id : nodes)
            heightfieldDisplay::drawFor(g, id, terrain, true, &pending);
        if (pending > 0 && !textures::waitForLoads(30.0))
            log::warn("capture: terrain layer maps still loading after 30 s, so captured without them");
    }
    const std::unordered_set<scene::NodeId> selected(g.selection().begin(), g.selection().end());
    // Selection is drawn with the wireframe, as the viewport does in component mode; a shaded capture is the clean image.
    const bool drawSelection = o.showSelection && o.display != "shaded";
    const bool componentMode = scene::components::mode() != scene::ComponentMode::Object;
    ViewportWidget* viewport = drawsAsViewport(o);
    if (viewport)
        captureViewport(s, *viewport, o, aspect);
    for (scene::NodeId id : viewport ? std::vector<scene::NodeId>() : nodes)
    {
        // Waiting for maps runs queued work, which can delete nodes gathered before it.
        scene::Node* n = g.node(id);
        if (!n)
            continue;
        if (terrain.drawsHeightfields())
            if (std::optional<render::HeightfieldDraw> hd = heightfieldDisplay::drawFor(g, id, terrain, showMaterials))
            {
                hd->world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
                hd->flags = (o.display != "wireframe" ? render::DrawShaded : 0u) | (o.display != "shaded" ? render::DrawWire : 0u);
                if (drawSelection && selected.contains(id))
                    hd->flags |= render::DrawSelected;
                s.heightfields.push_back(std::move(*hd));
                continue;
            }
        int smooth = int(n->as<int64_t>(scene::MeshNode::kSmoothPreview));
        scene::MeshPtr shown = smoothedFor(n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh), smooth);
        bool textured = showMaterials && shown;
        auto rm = renderMeshFor(shown, textured && needsTangents(*shown));
        if (!rm)
            continue;
        render::MeshDraw d;
        d.mesh = std::move(rm);
        if (textured)
        {
            std::vector<render::Material> materials = drawMaterials(*shown);
            viewportHooks::decorateMaterials(id, *shown, materials);
            d.materials = std::move(materials);
        }
        else if (randomColors)
            d.baseColor = viewportDisplay::randomColor(viewportDisplay::randomColorName(scene::Graph::current(), *n, viewportDisplay::randomByInstance()),
                                                       viewportDisplay::randomPalette(), viewportDisplay::randomSeed());
        d.world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        d.node = uint64_t(id);
        d.drawOffset = scene::drawOffset(*n);
        if (viewportDisplay::vertexColorMode() != render::VertexColorMode::Off && !geo::colors::displayed(*shown).empty())
        {
            d.vertexColors = viewportDisplay::vertexColorMode();
            d.colorChannel = viewportDisplay::colorChannel();
        }
        d.flags = 0;
        if (o.display != "wireframe" && !(shown && volumeDisplay::isVolumeMesh(*shown)))
            d.flags |= render::DrawShaded;
        if (o.display != "shaded")
            d.flags |= render::DrawWire;
        if (drawSelection && componentMode && selected.contains(id))
            d.wireColor = viewportDetail::componentPalette().wire;
        // Geometry nodes instances draw as the viewport draws them: each referenced mesh instanced, with instance colours.
        if (gn::InstanceViewPtr view = smooth == 0 ? gn::instanceViewFor(g, id) : nullptr)
            viewportDetail::pushInstanceDraws(s, d, *view, textured);
        else
            s.meshes.push_back(std::move(d));
        // A smoothed or modified mesh also shows the cage being edited, as Lila's component mode does.
        if (o.display != "shaded")
        {
            scene::MeshPtr cage = scene::components::mode() == scene::ComponentMode::Object ? scene::pieces::wireCage(g, id) : scene::modifiers::cage(g, id);
            if (cage && cage != shown)
                if (auto crm = renderMeshFor(cage))
                {
                    render::MeshDraw c;
                    c.mesh = std::move(crm);
                    c.world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
                    c.flags = render::DrawWire;
                    if (drawSelection && componentMode && selected.contains(id))
                        c.wireColor = viewportDetail::componentPalette().wire;
                    s.meshes.push_back(std::move(c));
                }
        }
        if (drawSelection)
            addSelection(s, id);
    }
    addDebugDraw(s);
    if (!viewport)
        viewportDisplay::applyInk(s, false, glm::vec2(float(w), float(h)));
    {
        ViewInfo view;
        view.view = s.view;
        view.proj = s.proj;
        view.eye = s.eye;
        view.width = w;
        view.height = h;
        view.camera = o.lookThrough.empty() && !o.yaw && !o.pitch ? (o.view == "side" ? "right" : o.view == "active" ? "persp" : o.view) : "persp";
        view.ortho = cam.ortho;
        view.film = cam.filmExtents();
        // Groom strands show as hair, as in the viewport.
        for (scene::NodeId id : g.nodes())
            if (scene::Node* n = g.node(id); n && n->type().isA("curve") && scene::effectivelyVisible(g, id))
                drawStrandsFor(s, *n, n->as<glm::dmat4>(scene::Transform::kWorldMatrix), view);
        // Point clouds at the detail this view needs, waiting for it to load. The viewport's own frame has them.
        if (!viewport)
            pointCloudDisplay::draw(
            s, view, double(h), g, [&](scene::NodeId id) { return scene::effectivelyVisible(g, id); }, [](scene::NodeId) { return glm::vec3(0.0f); }, true);
        if (!viewport)
            splatDisplay::draw(
            s, view, g, [&](scene::NodeId id) { return scene::effectivelyVisible(g, id); }, [](scene::NodeId) { return glm::vec3(0.0f); }, true);
        // The first pass asks for the planes' pictures; the second draws them once they have loaded.
        imagePlanes::drawInto(s, view);
        textures::waitForLoads(30.0);
        s.imagePlanes.clear();
        imagePlanes::drawInto(s, view);
        if (o.overlays && qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
            drawOverlays(s, view, g);
        if (o.hud && qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
        {
            OverlayPainter painter(s.overlayTris, 1.0);
            drawHud(painter, view, g, o.view == "active" ? activeViewport() : nullptr);
            if (ViewportTool* tool = o.view == "active" ? viewportTools::active() : nullptr)
                tool->draw(s, painter, view);
            s.atlas = overlayAtlas();
        }
    }
    if (o.label && qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
    {
        OverlayPainter painter(s.overlayTris, 1.0);
        painter.label(QPointF(10, 22), QString::fromStdString(viewLabel(o)));
        s.atlas = overlayAtlas();
    }

    std::vector<uint8_t> bgra;
    std::string err;
    render::Renderer::FrameStats stats;
    if (!r.renderOffscreen(std::move(s), w, h, bgra, &err, &stats, repeat, std::max(o.samples, 1)))
        throw std::runtime_error("capture failed: " + err);
    if (timing)
        *timing = {stats.gpuMs,         stats.aoMs,  stats.cpuMs,          stats.aoCpuMs,     stats.reflectionMs,
                   stats.flareMs,       stats.dofMs, stats.motionBlurMs,   stats.reflections, stats.reflectionNote,
                   stats.linesNote};
    QImage img(bgra.data(), w, h, w * 4, QImage::Format_ARGB32);
    return img.convertToFormat(QImage::Format_RGB32);
}

QImage tile(const std::vector<QImage>& images, int columns)
{
    if (images.empty())
        return {};
    columns = std::clamp(columns, 1, int(images.size()));
    int rows = (int(images.size()) + columns - 1) / columns;
    int tw = images[0].width(), th = images[0].height();
    QImage sheet(tw * columns, th * rows, QImage::Format_RGB32);
    sheet.fill(QColor(20, 20, 20));
    QPainter p(&sheet);
    for (size_t i = 0; i < images.size(); ++i)
        p.drawImage(int(i % columns) * tw, int(i / columns) * th, images[i]);
    // One-pixel gutters so tiles read as separate views.
    p.setPen(QColor(20, 20, 20));
    for (int c = 1; c < columns; ++c)
        p.drawLine(c * tw, 0, c * tw, sheet.height());
    for (int r = 1; r < rows; ++r)
        p.drawLine(0, r * th, sheet.width(), r * th);
    return sheet;
}

QImage turntable(Options o, int count, double pitch, int columns, std::vector<std::string>* labels, double startYaw)
{
    count = std::clamp(count, 1, 16);
    std::vector<QImage> images;
    for (int i = 0; i < count; ++i)
    {
        o.view = "three-quarter";
        o.yaw = startYaw + 360.0 * i / count;
        o.pitch = pitch;
        o.frame = true;
        images.push_back(render(o));
        if (labels)
            labels->push_back(viewLabel(o));
    }
    return tile(images, columns > 0 ? columns : count <= 4 ? count : (count + 1) / 2);
}

QImage sheet(Options o, const std::vector<std::string>& views, int columns)
{
    std::vector<QImage> images;
    for (const std::string& v : views)
    {
        o.view = v;
        o.yaw.reset();
        o.pitch.reset();
        o.frame = true;
        images.push_back(render(o));
    }
    return tile(images, columns > 0 ? columns : 2);
}

std::string png(const QImage& image)
{
    QByteArray bytes;
    QBuffer buf(&bytes);
    buf.open(QIODevice::WriteOnly);
    if (!image.save(&buf, "PNG"))
        throw std::runtime_error("PNG encoding failed");
    return bytes.toStdString();
}

namespace
{
using T = ArgType;

std::vector<FlagDef> optionFlags()
{
    return {
        {"view", "v", T::String, "active", "active, persp, three-quarter, front, back, left, right, side, top, bottom.",
         {"active", "persp", "three-quarter", "front", "back", "left", "right", "side", "top", "bottom"}},
        nodeFlag({"lookThrough", "lt", T::String, "", "A scene camera to look through, framed as it is, instead of view."}, "camera"),
        {"yaw", "", T::Float, nullptr, "Perspective angle around the up axis, degrees (0 front, 90 right)."},
        {"pitch", "", T::Float, nullptr, "Perspective elevation, degrees (negative looks down)."},
        {"width", "w", T::Int, nullptr, "Pixels (512 for one view, 320 per tile).", {}, {}, 16.0, 4096.0},
        {"height", "h", T::Int, nullptr, "Pixels (512 for one view, 320 per tile).", {}, {}, 16.0, 4096.0},
        {"display", "d", T::String, "wireOnShaded", "shaded, wireframe, wireOnShaded, or viewport to draw as the active view does (view=\"active\" only). Shaded shows no wire or selection.", {"shaded", "wireframe", "wireOnShaded", "viewport"}},
        {"isolate", "", T::Bool, false, "Only the selected objects."},
        {"objects", "", T::List, nullptr, "Only these objects and their children, framed."},
        {"frameSelection", "fs", T::Bool, false, "Frame the selected objects or components instead of everything shown."},
        {"grid", "", T::Bool, true, "Ground grid in perspective views."},
        {"showSelection", "", T::Bool, true, "With a wireframe display, tint selected components and outline selected terrains drawn from their heights. A shaded capture shows no selection."},
        {"samples", "", T::Int, 1, "Jittered frames averaged into the image: 16 or more gives a supersampled still.", {}, {}, 1.0, 1024.0},
        {"label", "", T::Bool, true, "Write the view's name in the top-left corner."},
        {"overlays", "ov", T::Bool, false, "Draw what the viewport draws over the scene too: locators, curves' draw overrides, Soft Net lines and knots, extension drawers."},
        {"hud", "", T::Bool, false, "Draw the heads-up readouts the view shows (the cursor taken at the view's centre), what the active tool draws, and the Drone Camera banner."},
    };
}

Options optionsFrom(const json& j)
{
    Options o;
    auto str = [&](const char* a, const char* b, std::string& out) {
        if (j.contains(a) && j[a].is_string())
            out = j[a].get<std::string>();
        else if (b && j.contains(b) && j[b].is_string())
            out = j[b].get<std::string>();
    };
    str("view", "camera", o.view);
    str("display", nullptr, o.display);
    str("lookThrough", "look_through", o.lookThrough);
    if (j.value("wireframe", false))
        o.display = "wireframe";
    for (auto [key, out] : {std::pair{"yaw", &o.yaw}, {"pitch", &o.pitch}})
        if (j.contains(key) && j[key].is_number())
            *out = j[key].get<double>();
    auto num = [&](const char* key, int& out) {
        if (j.contains(key) && j[key].is_number())
            out = j[key].get<int>();
    };
    num("width", o.width);
    num("height", o.height);
    num("samples", o.samples);
    if (j.contains("resolution") && j["resolution"].is_number())
        o.width = o.height = j["resolution"].get<int>();
    auto flag = [&](std::initializer_list<const char*> keys, bool& out) {
        for (const char* k : keys)
            if (j.contains(k) && j[k].is_boolean())
                out = j[k].get<bool>();
    };
    flag({"isolate", "isolate_selection"}, o.isolate);
    if (j.contains("objects") && j["objects"].is_array())
        for (const json& n : j["objects"])
            if (n.is_string())
                o.objects.push_back(n.get<std::string>());
    flag({"frameSelection", "frame_selection"}, o.frameSelection);
    flag({"grid"}, o.grid);
    flag({"showSelection", "show_selection"}, o.showSelection);
    flag({"label"}, o.label);
    flag({"overlays"}, o.overlays);
    flag({"hud"}, o.hud);
    return o;
}

json optionSchema()
{
    return {
        {"view", {{"type", "string"},
                  {"description", "active (default: the user's current view), persp/three-quarter, front, back, left, right, side, top, bottom"}}},
        {"look_through", {{"type", "string"}, {"description", "A scene camera to look through, framed as it is. Overrides view, yaw and pitch."}}},
        {"yaw", {{"type", "number"}, {"description", "Perspective orbit angle in degrees: 0 front, 90 right side, 180 back."}}},
        {"pitch", {{"type", "number"}, {"description", "Perspective elevation in degrees, negative looks down (default -20)."}}},
        {"width", {{"type", "integer"}, {"description", "Pixels (default 512, 320 per turntable tile: enough to judge shape)."}}},
        {"height", {{"type", "integer"}, {"description", "Pixels (default 512, 320 per turntable tile: enough to judge shape)."}}},
        {"display", {{"type", "string"}, {"enum", {"shaded", "wireframe", "wireOnShaded"}}, {"description", "Default wireOnShaded."}}},
        {"isolate_selection", {{"type", "boolean"}, {"description", "Show only the selected objects."}}},
        {"objects", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Show only these objects and their children, framed. Leaves the selection alone."}}},
        {"frame_selection", {{"type", "boolean"}, {"description", "Frame the selected objects/components rather than everything."}}},
        {"grid", {{"type", "boolean"}}},
        {"show_selection", {{"type", "boolean"}, {"description", "Highlight selected components (default true)."}}},
        {"samples", {{"type", "integer"}, {"description", "Jittered frames averaged into the image (default 1); 16+ for a supersampled still."}}},
    };
}

json imageContent(const QImage& img, const std::string& caption)
{
    QByteArray b64 = QByteArray::fromStdString(png(img)).toBase64();
    return json::array({{{"type", "image"}, {"data", b64.toStdString()}, {"mimeType", "image/png"}}, {{"type", "text"}, {"text", caption}}});
}

std::string sceneCounts()
{
    scene::Graph& g = scene::Graph::current();
    size_t meshes = 0, faces = 0, tris = 0;
    for (scene::NodeId id : g.nodes())
        if (scene::Node* n = g.node(id); n->type().isA("mesh") && scene::effectivelyVisible(g, id))
            if (scene::MeshPtr m = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh))
            {
                ++meshes;
                faces += m->numFaces();
                for (geo::Index f = 0; f < m->faceCapacity(); ++f)
                    if (m->faceValid(f))
                        tris += m->faceSize(f) - 2;
            }
    return std::format("{} visible meshes, {} faces, {} triangles", meshes, faces, tris);
}

void savePng(const QImage& img, const std::string& path)
{
    if (!img.save(QString::fromStdString(path), "PNG"))
        throw CommandError("cannot write " + path);
}

/** A baked stroke in world space, whether the camera sees it, and the Line Set it came from. */
struct BakedRun
{
    std::vector<glm::dvec3> points;
    bool visible = true;
    bool closed = false;
    size_t set = 0;
};

/** Splits strokes into the runs the camera sees and the runs surfaces hide, by rays from points along them to the eye. */
std::vector<BakedRun> visibleRuns(const std::vector<geo::ink::Stroke>& strokes, const geo::MeshBvh& occluders, const glm::dvec3& eye, bool ortho,
                                  const glm::dvec3& forward, double step, size_t set)
{
    std::vector<BakedRun> out;
    const auto seen = [&](const glm::dvec3& p, const glm::dvec3& n) {
        // Points are relative to the eye in the tree. A silhouette's ray to the eye runs along the surface it lies on, so
        // it starts off that surface, out along its normal and toward the eye by a sample step each.
        const glm::dvec3 rel = p - eye + n * step;
        const glm::dvec3 toEye = ortho ? -forward * (glm::length(rel) + 1.0) : -rel;
        const double clear = std::min(0.5, step / std::max(glm::length(toEye), 1e-9));
        return !occluders.occluded(rel + toEye * clear, toEye, 1.0 - clear - 1e-4);
    };
    for (const geo::ink::Stroke& st : strokes)
    {
        std::vector<glm::dvec3> dense, denseNormals;
        const size_t n = st.points.size() + (st.closed ? 1 : 0);
        for (size_t i = 0; i < n; ++i)
        {
            const glm::dvec3 p = st.points[i % st.points.size()];
            const glm::dvec3 nrm = i % st.points.size() < st.normals.size() ? st.normals[i % st.points.size()] : glm::dvec3(0.0);
            if (!dense.empty())
            {
                const glm::dvec3 a = dense.back(), na = denseNormals.back();
                const int pieces = int(std::min(64.0, std::ceil(glm::length(p - a) / step)));
                for (int k = 1; k < pieces; ++k)
                {
                    dense.push_back(a + (p - a) * (double(k) / pieces));
                    denseNormals.push_back(na + (nrm - na) * (double(k) / pieces));
                }
            }
            dense.push_back(p);
            denseNormals.push_back(nrm);
        }
        BakedRun cur;
        cur.set = set;
        for (size_t i = 0; i < dense.size(); ++i)
        {
            const glm::dvec3& p = dense[i];
            const bool v = seen(p, denseNormals[i]);
            if (!cur.points.empty() && v != cur.visible)
            {
                const glm::dvec3 last = cur.points.back();
                if (cur.points.size() > 1)
                    out.push_back(cur);
                cur.points = {last};
            }
            cur.visible = v;
            cur.points.push_back(p);
        }
        if (cur.points.size() > 1)
        {
            cur.closed = st.closed && out.empty() && cur.points.size() == dense.size();
            if (cur.closed)
                cur.points.pop_back();
            out.push_back(std::move(cur));
        }
    }
    return out;
}

std::string svgColor(const glm::vec4& linear)
{
    const auto encode = [](float c) {
        c = std::clamp(c, 0.0f, 1.0f);
        const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
        return int(std::lround(s * 255.0f));
    };
    return std::format("#{:02x}{:02x}{:02x}", encode(linear.r), encode(linear.g), encode(linear.b));
}

json inkBake(const Args& a)
{
    LILA_ZONE();
    Options o;
    o.view = a.get<std::string>("view", "active");
    o.lookThrough = a.get<std::string>("camera", "");
    o.width = std::clamp(a.get<int>("width", 1920), 16, 16384);
    o.height = std::clamp(a.get<int>("height", 1080), 16, 16384);
    const double aspect = double(o.width) / double(o.height);
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    const std::vector<scene::NodeId> nodes = shownMeshes(false);
    if (nodes.empty())
        throw CommandError("inkBake: nothing is shown");
    Box subject = worldBounds(nodes, false);
    const Camera cam = cameraFor(o, aspect, subject);
    const glm::dmat4 view = cam.view(), proj = cam.proj(aspect), camera = glm::inverse(view);
    const glm::dvec3 eye(camera[3]), forward = -glm::normalize(glm::dvec3(camera[2]));
    const bool ortho = cam.ortho;

    // Every shown surface occludes, relative to the eye so floats keep their precision.
    std::vector<glm::vec3> corners;
    for (scene::NodeId id : nodes)
    {
        const scene::Node* n = g.node(id);
        const scene::MeshPtr& m = n ? n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh) : nullptr;
        if (!m)
            continue;
        const glm::dmat4 world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        for (geo::Index f = 0; f < m->faceCapacity(); ++f)
            if (m->faceValid(f))
            {
                const std::vector<geo::Index> pts = m->facePoints(f);
                for (size_t i = 1; i + 1 < pts.size(); ++i)
                    for (geo::Index p : {pts[0], pts[i], pts[i + 1]})
                        corners.push_back(glm::vec3(glm::dvec3(world * glm::dvec4(m->position(p), 1.0)) - eye));
            }
    }
    geo::MeshBvh occluders;
    occluders.buildSoup(corners);

    namespace ik = scene::ink;
    std::vector<scene::Node*> sets;
    for (scene::Node* set : ik::sets(g))
        if (set->as<bool>(ik::kStrokes))
            sets.push_back(set);
    std::vector<inkStrokes::Style> styles;
    for (scene::Node* set : sets)
        styles.push_back(inkStrokes::styleOf(*set));
    if (styles.empty())
        styles.emplace_back();
    const glm::dvec3 extent = subject.empty() ? glm::dvec3(100.0) : subject.hi - subject.lo;
    const double step = std::max(extent.x, std::max(extent.y, extent.z)) / 400.0;
    const bool keepHidden = a.get<bool>("hidden", false);
    const double minLength = std::max(a.get<double>("minLength", 0.0), 0.0);

    std::vector<BakedRun> runs;
    for (size_t si = 0; si < styles.size(); ++si)
        for (scene::NodeId id : nodes)
        {
            const scene::Node* n = g.node(id);
            if (!sets.empty() && !ik::includes(g, *sets[si], id))
                continue;
            if (const int lines = n->type().attrIndex(ik::kObjectLines); lines >= 0 && !n->as<bool>(lines))
                continue;
            render::MeshDraw d;
            d.node = uint64_t(id);
            const glm::dmat4 world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
            std::vector<BakedRun> more = visibleRuns(inkStrokes::worldStrokes(g, d, world, styles[si].options, eye, ortho, forward), occluders, eye,
                                                     ortho, forward, std::max(step, 1e-3), si);
            for (BakedRun& r : more)
            {
                double length = 0.0;
                for (size_t i = 1; i < r.points.size(); ++i)
                    length += glm::length(r.points[i] - r.points[i - 1]);
                if ((r.visible || keepHidden) && length >= minLength)
                    runs.push_back(std::move(r));
            }
        }

    json out = {{"strokes", runs.size()}};
    if (const std::string svg = a.get<std::string>("svg", ""); !svg.empty())
    {
        std::ofstream f(std::filesystem::path(svg), std::ios::binary);
        if (!f)
            throw CommandError("inkBake: cannot write " + svg);
        const glm::dmat4 vp = proj * view;
        f << std::format("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{}\" height=\"{}\" viewBox=\"0 0 {} {}\">\n", o.width, o.height, o.width,
                         o.height);
        for (const BakedRun& r : runs)
        {
            const inkStrokes::Style& st = styles[r.set];
            std::string d;
            for (size_t i = 0; i < r.points.size(); ++i)
            {
                const glm::dvec4 clip = vp * glm::dvec4(r.points[i], 1.0);
                if (clip.w <= 1e-9)
                    continue;
                const double x = (clip.x / clip.w * 0.5 + 0.5) * o.width, y = (0.5 - clip.y / clip.w * 0.5) * o.height;
                d += std::format("{}{:.2f} {:.2f}", d.empty() ? "M" : " L", x, y);
            }
            if (d.empty())
                continue;
            if (r.closed)
                d += " Z";
            const float opacity = st.color.a * (r.visible ? 1.0f : st.hiddenOpacity);
            const std::string dash = !r.visible && st.hidden == inkStrokes::Style::Hidden::Dashed
                                         ? std::format(" stroke-dasharray=\"{:.1f} {:.1f}\"", std::max(st.width * 3.0f, 4.0f), std::max(st.width * 2.1f, 2.8f))
                                     : r.visible && st.dash > 0.0f ? std::format(" stroke-dasharray=\"{:.1f} {:.1f}\"", st.dash, st.gap)
                                                                   : std::string();
            f << std::format("<path d=\"{}\" fill=\"none\" stroke=\"{}\" stroke-width=\"{:.2f}\" stroke-opacity=\"{:.3f}\" stroke-linecap=\"round\" "
                             "stroke-linejoin=\"round\"{}/>\n",
                             d, svgColor(st.color), st.width, opacity, dash);
        }
        f << "</svg>\n";
        out["svg"] = svg;
    }
    if (a.get<bool>("curves", true) && !runs.empty())
    {
        UndoChunk chunk("Ink Bake");
        std::map<size_t, json> perSet;
        for (const BakedRun& r : runs)
        {
            json pts = json::array();
            for (const glm::dvec3& p : r.points)
                pts.push_back({p.x, p.y, p.z});
            const std::string name =
                ops::execute("curve", {{"points", pts}, {"type", "poly"}, {"closed", r.closed}, {"name", r.visible ? "inkStroke" : "inkHidden"}})
                    .get<std::string>();
            perSet[r.set].push_back(name);
        }
        json groups = json::array();
        for (auto& [set, names] : perSet)
            groups.push_back(ops::execute("group", {{"args", names}, {"name", (sets.empty() ? std::string("ink") : sets[set]->name()) + "Strokes"}}));
        out["groups"] = groups;
    }
    return out;
}
} // namespace

json imageResult(const QImage& img, const std::string& caption)
{
    return imageContent(img, caption);
}

void registerCommands()
{
    ops::registerCommand({
        .name = "inkBake",
        .doc = "Bake what Ink's strokes draw from a view into curves (and an SVG): silhouettes, creases, borders and marked edges of "
               "the Line Sets with strokes on (or all of them with none), split where surfaces hide them. Curves group per Line Set and "
               "can be swept into meshes or sent on. Returns {strokes, groups, svg}.",
        .flags = {{"view", "v", T::String, "active", "View to bake from, as captureView names them."},
                  {"camera", "cam", T::String, nullptr, "Bake from this camera instead."},
                  {"width", "w", T::Int, 1920, "SVG width, pixels; also the view's aspect."},
                  {"height", "h", T::Int, 1080, "SVG height, pixels."},
                  {"hidden", "hd", T::Bool, false, "Keep the hidden parts too, as their own curves."},
                  {"minLength", "ml", T::Float, 0.0, "Drop strokes shorter than this, cm."},
                  {"curves", "c", T::Bool, true, "Make curves. Off writes only the SVG."},
                  {"svg", "s", T::String, nullptr, "SVG file to write the strokes to, as they look from the view."}},
        .run = [](const Args& a) -> json { return inkBake(a); },
    });
    std::vector<FlagDef> flags = optionFlags();
    flags.push_back({"path", "p", T::String, nullptr, "PNG file to write."});
    ops::registerCommand({
        .name = "captureView",
        .doc = "Render the scene offscreen from a named view or angle and save a PNG. Never moves a viewport's camera, works with Lila in "
               "the background and in batch mode. Returns the path.",
        .flags = flags,
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (!a.has("path"))
                throw CommandError("captureView: give path=");
            json opts = a.flags;
            opts.erase("path");
            try
            {
                savePng(render(optionsFrom(opts)), a.get<std::string>("path"));
            }
            catch (const std::runtime_error& e)
            {
                throw CommandError(std::string("captureView: ") + e.what());
            }
            return a.get<std::string>("path");
        },
    });

    std::vector<FlagDef> mflags = optionFlags();
    mflags.push_back({"frames", "", T::Int, 20, "Frames to draw. The result is their median.", {}, {}, 1.0, 1000.0});
    mflags.push_back({"ambientOcclusion", "ao", T::Bool, nullptr, "Force ambient occlusion on or off instead of the viewport pref."});
    ops::registerCommand({
        .name = "measureView",
        .doc = "Draw the scene offscreen several times like captureView and return the median GPU time per frame in ms. It has the "
               "ambient occlusion and post pass shares, and the render thread's time recording it: {gpuMs, aoMs, cpuMs, aoCpuMs, reflectionMs, "
               "flareMs, dofMs, motionBlurMs, reflections (which ran), reflectionNote (why not what was asked), linesNote (why some lines aren't drawn), frames}. 0 where the GPU has no timestamps.",
        .flags = mflags,
        .undoable = false,
        .run = [](const Args& a) -> json {
            Options o = optionsFrom(a.flags);
            o.label = false;
            if (a.has("ambientOcclusion"))
                o.ambientOcclusion = a.get<bool>("ambientOcclusion");
            int frames = std::clamp(a.get<int>("frames", 20), 1, 1000);
            Timing t;
            try
            {
                render(o, &t, frames);
            }
            catch (const std::runtime_error& e)
            {
                throw CommandError(std::string("measureView: ") + e.what());
            }
            static const char* kReflections[] = {"environment", "screenSpace", "rayTraced"};
            return json{{"gpuMs", t.gpuMs},
                        {"aoMs", t.aoMs},
                        {"cpuMs", t.cpuMs},
                        {"aoCpuMs", t.aoCpuMs},
                        {"reflectionMs", t.reflectionMs},
                        {"flareMs", t.flareMs},
                        {"dofMs", t.dofMs},
                        {"motionBlurMs", t.motionBlurMs},
                        {"reflections", kReflections[std::clamp(t.reflections, 0, 2)]},
                        {"reflectionNote", t.reflectionNote},
                        {"linesNote", t.linesNote},
                        {"frames", frames}};
        },
    });

    ops::registerCommand({
        .name = "viewportStats",
        .doc = "The active viewport's last finished frame as the GPU measured it: {frames, gpuMs, aoMs, cpuMs, meshDrawCalls, meshUploads, streamedTextures, streamedMB, pathSamples, renderer, linesNote (why some lines aren't drawn)}. pathSamples is how many samples the path-traced view has added up (0 when it is off). "
               "The frames value counts frames drawn so far, so two calls apart give the frame rate. meshUploads counts GPU mesh copies the same way. Unlike measureView it times what the "
               "view really draws, components and highlights included. When an external renderer such as a Hydra delegate draws "
               "the view, rendererStats holds what it reports.",
        .undoable = false,
        .run = [](const Args&) -> json {
            ViewportWidget* vp = activeViewport();
            if (!vp)
                throw CommandError("viewportStats: no viewport");
            const render::Renderer::FrameStats st = vp->frameStats();
            json out{{"frames", st.frames}, {"gpuMs", st.gpuMs}, {"aoMs", st.aoMs}, {"cpuMs", st.cpuMs}, {"meshDrawCalls", st.meshDrawCalls},
                     {"meshUploads", st.meshUploads}, {"streamedTextures", st.streamedTextures},
                     {"streamedMB", double(st.streamedBytes) / 1048576.0}, {"pathSamples", st.pathSamples}, {"renderer", viewportRenderers::selected(vp->hudPanel())}, {"linesNote", st.linesNote}};
            if (json rs = viewportRenderers::stats(vp->hudPanel()); !rs.is_null())
                out["rendererStats"] = std::move(rs);
            return out;
        },
    });

    ops::registerCommand({
        .name = "viewportInspect",
        .doc = "What the active viewport draws and counts now: {hud: {scene, objects, components, uniqueTris, uniqueObjectTris}, size: [width, height], draws: "
               "{count, placements, nodes, flags}, picked}. picked, with pick, is what a click (two equal corners) or marquee there "
               "would select. For checking the view in tests and scripts.",
        .flags = {{"pick", "", T::List, nullptr, "Widget pixels: [x, y] for a click, or [x0, y0, x1, y1] for a marquee."},
                  {"path", "p", T::String, nullptr, "Also render the view's live frame (tools and their drawing included) offscreen to this PNG."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            ViewportWidget* vp = activeViewport();
            if (!vp)
                throw CommandError("viewportInspect: no viewport");
            if (a.has("path"))
            {
                const int w = std::max(vp->width(), 64), h = std::max(vp->height(), 64);
                std::vector<uint8_t> bgra;
                std::string err;
                if (!render::Renderer::get().renderOffscreen(vp->liveFrame(), w, h, bgra, &err))
                    throw CommandError("viewportInspect: render failed: " + err);
                QImage img(bgra.data(), w, h, w * 4, QImage::Format_ARGB32);
                if (!img.convertToFormat(QImage::Format_RGB32).save(QString::fromStdString(a.get<std::string>("path"))))
                    throw CommandError("viewportInspect: cannot write " + a.get<std::string>("path"));
            }
            std::optional<QRectF> pick;
            if (a.has("pick"))
            {
                const json p = a.flags["pick"];
                if (p.size() != 2 && p.size() != 4)
                    throw CommandError("viewportInspect: pick takes [x, y] or [x0, y0, x1, y1]");
                const QPointF from(p[0].get<double>(), p[1].get<double>());
                pick = QRectF(from, p.size() == 4 ? QPointF(p[2].get<double>(), p[3].get<double>()) : from);
            }
            return vp->inspect(pick);
        },
    });

    std::vector<FlagDef> tflags = optionFlags();
    tflags.push_back({"path", "p", T::String, nullptr, "PNG file to write."});
    tflags.push_back({"count", "c", T::Int, 4, "Views around the up axis, starting at the front.", {}, {}, 1.0, 16.0});
    tflags.push_back({"columns", "", T::Int, 0, "Tiles per row; 0 picks.", {}, {}, 0.0});
    tflags.push_back({"views", "", T::List, nullptr, "Named views to tile instead of a turn, e.g. ['front', 'right', 'top', 'persp']."});
    ops::registerCommand({
        .name = "captureTurntable",
        .doc = "Render several views offscreen and tile them into one PNG contact sheet (row by row): count angles around the subject, "
               "or the named views. Returns the path.",
        .flags = tflags,
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (!a.has("path"))
                throw CommandError("captureTurntable: give path=");
            json opts = a.flags;
            Options o = optionsFrom(opts);
            o.width = a.has("width") ? o.width : 320;
            o.height = a.has("height") ? o.height : 320;
            try
            {
                QImage img;
                if (a.has("views"))
                    img = sheet(o, a.flags["views"].get<std::vector<std::string>>(), a.get<int>("columns"));
                else
                    img = turntable(o, a.get<int>("count", 4), a.has("pitch") ? a.get<double>("pitch") : -15.0, a.get<int>("columns"));
                savePng(img, a.get<std::string>("path"));
            }
            catch (const std::runtime_error& e)
            {
                throw CommandError(std::string("captureTurntable: ") + e.what());
            }
            return a.get<std::string>("path");
        },
    });
}

void registerMcpTools()
{
    mcp::Server& s = mcp::Server::get();

    json props = optionSchema();
    s.addTool({
        .name = "viewport_capture",
        .description = "Look at your work. Renders the scene offscreen and returns a PNG image. Works while Lila is in the background "
                       "and never moves the user's camera. Default view 'active' is what the user sees. Use front/right/top for "
                       "orthographic silhouettes and isolate_selection/frame_selection to zoom in on a part. Wireframe is drawn "
                       "over shaded by default so you can judge topology.",
        .inputSchema = {{"type", "object"}, {"properties", props}},
        .runContent = [](const json& args) {
            Options o = optionsFrom(args);
            QImage img = render(o);
            return imageContent(img, std::format("{} view, {}x{}, {}. {}", viewLabel(o), img.width(), img.height(), o.display, sceneCounts()));
        },
    });

    json tprops = optionSchema();
    tprops["count"] = {{"type", "integer"}, {"description", "Angles around the subject (default 4: front, right, back, left)."}};
    tprops["columns"] = {{"type", "integer"}, {"description", "Tiles per row (default picks)."}};
    tprops["views"] = {{"type", "array"},
                       {"items", {{"type", "string"}}},
                       {"description", "Named views instead of a turn, e.g. [\"front\", \"right\", \"top\", \"persp\"]."}};
    tprops["pitch"] = {{"type", "number"}, {"description", "Elevation for the turn, degrees (default -15)."}};
    tprops["corners"] = {{"type", "boolean"},
                         {"description", "Four views from above the subject's corners (yaw 45, 135, 225, 315, pitch -30) instead of the sides: "
                                         "each shows two faces and the top, for judging proportions and contact."}};
    s.addTool({
        .name = "capture_turntable",
        .description = "Several views of the scene in one contact-sheet PNG, to judge silhouette and proportions from every side in one "
                       "call. Tiles run left to right, top to bottom. The text block lists them. Default 4 angles (front, right, "
                       "back, left) at 320px each, or pass views=[\"front\",\"right\",\"top\",\"persp\"].",
        .inputSchema = {{"type", "object"}, {"properties", tprops}},
        .runContent = [](const json& args) {
            Options o = optionsFrom(args);
            if (!args.contains("width") && !args.contains("resolution"))
                o.width = 320;
            if (!args.contains("height") && !args.contains("resolution"))
                o.height = 320;
            std::vector<std::string> labels;
            QImage img;
            int columns = args.value("columns", 0);
            if (args.contains("views") && args["views"].is_array())
            {
                labels = args["views"].get<std::vector<std::string>>();
                img = sheet(o, labels, columns);
            }
            else if (args.value("corners", false))
                img = turntable(o, 4, args.value("pitch", -30.0), columns, &labels, 45.0);
            else
                img = turntable(o, args.value("count", 4), args.value("pitch", -15.0), columns, &labels);
            std::string list;
            for (const std::string& l : labels)
                list += (list.empty() ? "" : ", ") + l;
            return imageContent(img, std::format("Tiles in order: {}. {}x{} overall. {}", list, img.width(), img.height(), sceneCounts()));
        },
    });
}
} // namespace lila::ui::capture
