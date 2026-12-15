// Drawing: each domain's current frame as a volume (smoke scattering, fire glowing), and wire shapes for the domain
// box, emitters, colliders and forces.

#include "Plume.h"

#include <lila/Graph.h>
#include <lila/Log.h>
#include <lila/Profile.h>
#include <lila/Transform.h>
#include <lila/Viewport.h>
#include <lila/Volumes.h>

#include <glm/gtc/constants.hpp>

#include <map>
#include <mutex>

using namespace lila;
using namespace lila::scene;

namespace plume
{
namespace
{
/** A frame as renderer grids, kept while the frame and its look stay the same, so the renderer reuses its upload. */
struct Drawn
{
    std::weak_ptr<const Frame> frame;
    int fireSource = 0;
    float range = 0.0f;
    glm::dmat4 cropToDomain{1.0};
    glm::ivec3 dims{0};
    std::shared_ptr<const std::vector<float>> density, heat;
    float peak = 0.0f;
};

std::mutex gDrawnMutex;
std::map<NodeId, Drawn> gDrawn;

const Drawn* grids(NodeId id, const std::shared_ptr<const Frame>& f, const Look& look)
{
    std::lock_guard lock(gDrawnMutex);
    Drawn& d = gDrawn[id];
    if (d.frame.lock() == f && d.fireSource == int(look.fireSource) && d.range == look.temperatureRange)
        return &d;
    LILA_ZONE_N("Plume grids");
    d = Drawn{};
    d.frame = f;
    d.fireSource = int(look.fireSource);
    d.range = look.temperatureRange;
    std::vector<float> density = f->decode(f->density);
    std::vector<float> heat;
    if (look.fireSource == FireSource::Flame)
        heat = f->decode(f->flame);
    else
    {
        heat = f->decode(f->temperature);
        for (float& h : heat)
            h = std::clamp(h / look.temperatureRange, 0.0f, 1.0f);
    }
    for (float& h : heat)
        h = std::clamp(h, 0.0f, 1.0f);
    glm::dmat4 m = f->cropToDomain();
    auto values = std::make_shared<std::vector<float>>();
    auto heatOut = std::make_shared<std::vector<float>>();
    d.dims = ui::volumeDisplay::reduceGrid(f->size, density.data(), heat.data(), m, *values, heatOut.get(), d.peak);
    d.cropToDomain = m;
    d.density = std::move(values);
    d.heat = std::move(heatOut);
    return &d;
}

bool visible(Graph& g, NodeId id)
{
    for (NodeId n = id; n != kNoNode; n = g.parent(n))
        if (const Node* node = g.node(n); node && node->type().attrIndex("visibility") >= 0 && !node->as<bool>(Transform::kVisibility))
            return false;
    return true;
}

std::vector<NodeId> domains(Graph& g)
{
    static uint64_t structure = 0;
    static std::vector<NodeId> found;
    if (g.structure() != structure)
    {
        structure = g.structure();
        found.clear();
        for (NodeId id : g.nodes())
            if (const Node* n = g.node(id); n && isDomain(*n))
                found.push_back(id);
    }
    return found;
}

void collect(std::vector<render::VolumeDraw>& out)
{
    Graph& g = Graph::current();
    for (NodeId id : domains(g))
    {
        const Node* n = g.node(id);
        if (!n || !flag(*n, "enabled") || !flag(*n, "display") || !visible(g, id))
            continue;
        std::shared_ptr<const Frame> f;
        try
        {
            f = frameToDraw(g, id);
        }
        catch (const std::exception& e)
        {
            log::warn("Plume: {}: {}", n->name(), e.what());
            continue;
        }
        if (!f || f->voxels() == 0)
            continue;
        const Look look = lookOf(*n);
        const Drawn* d = grids(id, f, look);
        if (!d->density || (d->peak <= 0.0f && f->peakFlame <= 0.0f && f->peakTemperature <= 0.0f))
            continue;
        render::VolumeDraw v;
        v.indexToWorld = n->as<glm::dmat4>(Transform::kWorldMatrix) * d->cropToDomain;
        v.dims = d->dims;
        v.values = d->density;
        v.peak = std::max(d->peak, 1e-4f);
        v.density = look.smokeDensity;
        const glm::vec3 albedo = look.smokeColor * (1.0f - look.absorption);
        v.scatter = albedo;
        v.absorption = glm::vec3(1.0f) - albedo;
        v.anisotropy = look.anisotropy;
        v.heat = d->heat;
        v.heatTemperature = look.fireTemperature;
        v.heatIntensity = look.fireIntensity * kFireRadiance;
        v.heatTint = look.fireTint;
        v.node = uint64_t(id);
        out.push_back(std::move(v));
    }
}

void line(ui::drawOverrides::DrawContext& c, const glm::dvec3& a, const glm::dvec3& b, const glm::vec4& color)
{
    c.frame.lines.push_back({glm::dvec3(c.world * glm::dvec4(a, 1.0)), color});
    c.frame.lines.push_back({glm::dvec3(c.world * glm::dvec4(b, 1.0)), color});
}

void box(ui::drawOverrides::DrawContext& c, const glm::dvec3& lo, const glm::dvec3& hi, const glm::vec4& color)
{
    for (int e = 0; e < 12; ++e)
    {
        const int axis = e / 4, a = (axis + 1) % 3, b = (axis + 2) % 3;
        glm::dvec3 p = lo, q = lo;
        p[a] = q[a] = (e & 1) ? hi[a] : lo[a];
        p[b] = q[b] = (e & 2) ? hi[b] : lo[b];
        q[axis] = hi[axis];
        line(c, p, q, color);
    }
}

void circle(ui::drawOverrides::DrawContext& c, const glm::dvec3& centre, const glm::dvec3& u, const glm::dvec3& v, double r, const glm::vec4& color)
{
    constexpr int kSegments = 32;
    for (int i = 0; i < kSegments; ++i)
    {
        const double a0 = glm::two_pi<double>() * i / kSegments, a1 = glm::two_pi<double>() * (i + 1) / kSegments;
        line(c, centre + (u * std::cos(a0) + v * std::sin(a0)) * r, centre + (u * std::cos(a1) + v * std::sin(a1)) * r, color);
    }
}

void drawShape(ui::drawOverrides::DrawContext& c, const Node& n)
{
    const Shape shape = Shape(whole(n, "shape"));
    const glm::dvec3 x(1, 0, 0), y(0, 1, 0), z(0, 0, 1);
    const double r = num(n, "radius");
    switch (shape)
    {
    case Shape::Sphere:
        circle(c, {}, x, y, r, c.color);
        circle(c, {}, y, z, r, c.color);
        circle(c, {}, z, x, r, c.color);
        break;
    case Shape::Box:
    {
        const glm::dvec3 h = vec(n, "size") * 0.5;
        box(c, -h, h, c.color);
        break;
    }
    case Shape::Cylinder:
    {
        const double h = num(n, "height") * 0.5;
        circle(c, {0, -h, 0}, x, z, r, c.color);
        circle(c, {0, h, 0}, x, z, r, c.color);
        for (const glm::dvec3& s : {x, -x, z, -z})
            line(c, s * r + glm::dvec3(0, -h, 0), s * r + glm::dvec3(0, h, 0), c.color);
        break;
    }
    default:
        // Mesh shapes draw as the mesh itself; a small cross marks the node.
        for (const glm::dvec3& a : {x, y, z})
            line(c, -a * 5.0, a * 5.0, c.color);
        break;
    }
}

void drawDomain(ui::drawOverrides::DrawContext& c)
{
    const Box b = domainBox(c.node);
    const glm::vec4 color = c.highlight == ui::drawOverrides::Highlight::None ? glm::vec4(0.9f, 0.45f, 0.1f, 1.0f) : c.color;
    box(c, b.lo, b.hi, color);
}

void drawEmitter(ui::drawOverrides::DrawContext& c)
{
    drawShape(c, c.node);
    const glm::dvec3 v = vec(c.node, "velocity");
    if (glm::length(v) > 1e-6)
    {
        // The velocity as an arrow, 1 cm per cm/s up to the shape's size, in world space under the node.
        const glm::dvec3 local = glm::inverse(glm::dmat3(c.world)) * v;
        const double len = std::min(glm::length(v), std::max(num(c.node, "radius"), 10.0) * 2.0);
        line(c, {}, glm::normalize(local) * len, c.color);
    }
}

void drawCollider(ui::drawOverrides::DrawContext& c) { drawShape(c, c.node); }

void drawForce(ui::drawOverrides::DrawContext& c)
{
    const glm::dvec3 x(1, 0, 0), y(0, 1, 0), z(0, 0, 1);
    const double r = num(c.node, "radius");
    const double size = r > 0.0 ? r : 20.0;
    switch (whole(c.node, "kind"))
    {
    case 0:
        line(c, -y * size * 0.5, y * size * 0.5, c.color);
        line(c, y * size * 0.5, y * size * 0.3 + x * size * 0.1, c.color);
        line(c, y * size * 0.5, y * size * 0.3 - x * size * 0.1, c.color);
        break;
    case 2:
        circle(c, {}, x, z, size * 0.5, c.color);
        line(c, -y * size * 0.5, y * size * 0.5, c.color);
        break;
    default:
        for (const glm::dvec3& a : {x, y, z})
            line(c, -a * size * 0.3, a * size * 0.3, c.color);
        break;
    }
    if (r > 0.0)
    {
        circle(c, {}, x, y, r, c.color);
        circle(c, {}, z, x, r, c.color);
    }
}

bool guidesShown(const ui::ViewInfo& view) { return ui::viewOverlays::shown(kGuidesOverlay, view.camera); }

/** A shape's drawer, silent in views that hide the guides. */
template <void (*Draw)(ui::drawOverrides::DrawContext&)> void guide(ui::drawOverrides::DrawContext& c)
{
    if (guidesShown(c.view))
        Draw(c);
}

std::optional<double> pickNear(const ui::drawOverrides::PickContext& c, double worldRadius)
{
    const glm::dvec3 centre(c.world[3]);
    const std::optional<QPointF> s = c.view.project(centre);
    if (!s)
        return std::nullopt;
    const double pixels = worldRadius / std::max(c.view.unitsPerPixel(centre), 1e-9);
    if (!c.click)
    {
        const QRectF rect = QRectF(c.a, c.b).normalized();
        return rect.contains(*s) ? std::optional<double>(0.0) : std::nullopt;
    }
    const double d = std::hypot(s->x() - c.a.x(), s->y() - c.a.y());
    return d <= std::max(pixels, ui::drawOverrides::kClickPixels) ? std::optional<double>(std::max(0.0, d - pixels)) : std::nullopt;
}
} // namespace

void registerDisplay(ext::Context& ctx)
{
    ctx.add(ui::volumeDisplay::providers(), "volumeProviders", "plume", ui::volumeDisplay::Provider{.collect = collect});
    ui::viewOverlays::add(ctx, {.id = kGuidesOverlay,
                                .label = "Plume Guides",
                                .doc = "The boxes and shapes of Plume domains, emitters, colliders and forces. The effects stay.",
                                .keywords = {"plume", "domain", "box", "bounds", "emitter", "wireframe"}});
    ui::drawOverrides::add(ctx, {.id = "plume.domain", .nodeType = kDomainType, .draw = guide<drawDomain>, .bounds = [](const Node& n) {
                                 const Box b = domainBox(n);
                                 return std::optional(std::pair(b.lo, b.hi));
                             }});
    ui::drawOverrides::add(ctx, {.id = "plume.emitter", .nodeType = kEmitterType, .draw = guide<drawEmitter>,
                             .pick = [](const ui::drawOverrides::PickContext& c) { return guidesShown(c.view) ? pickNear(c, num(c.node, "radius")) : std::nullopt; }});
    ui::drawOverrides::add(ctx, {.id = "plume.collider", .nodeType = kColliderType, .draw = guide<drawCollider>,
                             .pick = [](const ui::drawOverrides::PickContext& c) { return guidesShown(c.view) ? pickNear(c, num(c.node, "radius")) : std::nullopt; }});
    ui::drawOverrides::add(ctx, {.id = "plume.force", .nodeType = kForceType, .draw = guide<drawForce>,
                             .pick = [](const ui::drawOverrides::PickContext& c) { return guidesShown(c.view) ? pickNear(c, 10.0) : std::nullopt; }});
    ctx.track("plume:drawn", [] {
        std::lock_guard lock(gDrawnMutex);
        gDrawn.clear();
    });
}
} // namespace plume
