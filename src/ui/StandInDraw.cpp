#include "ui/DrawOverrides.h"

#include "scene/Graph.h"
#include "scene/StandIns.h"
#include "ui/MaterialDraw.h"
#include "ui/MeshCache.h"

#include <QRectF>

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

/** How an object that isn't loaded in full shows and picks: its proxy as a mesh, or its box as lines. */
namespace lila::ui
{
namespace
{
using Box = std::pair<glm::dvec3, glm::dvec3>;

template <class T> const T& attr(const scene::Node& n, const char* name) { return n.as<T>(n.type().attrIndex(name)); }

scene::MeshPtr meshOf(const scene::Node& n) { return attr<scene::MeshPtr>(n, scene::standIns::kMesh); }

std::optional<Box> boundsOf(const scene::Node& n)
{
    const Box b{attr<glm::dvec3>(n, scene::standIns::kMin), attr<glm::dvec3>(n, scene::standIns::kMax)};
    return b.first == b.second ? std::nullopt : std::optional<Box>(b);
}

/** The box's corners in the world, or a small cube at the object's pivot when nothing says how big it is. */
std::array<glm::dvec3, 8> corners(const scene::Node& n, const glm::dmat4& world)
{
    const Box b = boundsOf(n).value_or(Box{glm::dvec3(-5.0), glm::dvec3(5.0)});
    std::array<glm::dvec3, 8> out;
    for (int i = 0; i < 8; ++i)
        out[size_t(i)] = glm::dvec3(world * glm::dvec4(i & 1 ? b.second.x : b.first.x, i & 2 ? b.second.y : b.first.y, i & 4 ? b.second.z : b.first.z, 1.0));
    return out;
}

template <class F> void eachEdge(const std::array<glm::dvec3, 8>& c, F&& f)
{
    for (int i = 0; i < 8; ++i)
        for (int bit : {1, 2, 4})
            if (!(i & bit))
                f(c[size_t(i)], c[size_t(i | bit)]);
}

void draw(drawOverrides::DrawContext& c)
{
    const bool lit = c.highlight != drawOverrides::Highlight::None;
    const scene::MeshPtr mesh = meshOf(c.node);
    if (!mesh)
    {
        eachEdge(corners(c.node, c.world), [&](const glm::dvec3& a, const glm::dvec3& b) {
            c.frame.lines.push_back({glm::vec3(a), c.color});
            c.frame.lines.push_back({glm::vec3(b), c.color});
        });
        return;
    }
    render::MeshDraw d;
    d.mesh = renderMeshFor(mesh, needsTangents(*mesh));
    if (!d.mesh)
        return;
    d.world = c.world;
    if (materialsShown())
        d.materials = drawMaterials(*mesh);
    d.flags = render::DrawShaded | (lit ? render::DrawWire : 0u);
    d.wireColor = c.color;
    d.node = c.node.id();
    c.frame.meshes.push_back(std::move(d));
}

double segmentDistance(const QPointF& p, const QPointF& a, const QPointF& b)
{
    const QPointF d = b - a;
    const double len2 = QPointF::dotProduct(d, d);
    const double t = len2 > 0.0 ? std::clamp(QPointF::dotProduct(p - a, d) / len2, 0.0, 1.0) : 0.0;
    const QPointF off = p - (a + d * t);
    return std::hypot(off.x(), off.y());
}

/** A box is picked by its edges, so what stands inside it stays easy to click. */
std::optional<double> pick(const drawOverrides::PickContext& c)
{
    const std::array<glm::dvec3, 8> box = corners(c.node, c.world);
    if (!c.click)
    {
        QRectF seen;
        for (const glm::dvec3& p : box)
            if (const auto s = c.view.project(p))
                seen = seen.isNull() ? QRectF(*s, QSizeF(1e-3, 1e-3)) : seen.united(QRectF(*s, QSizeF(1e-3, 1e-3)));
        return !seen.isNull() && seen.intersects(QRectF(c.a, c.b).normalized()) ? std::optional<double>(0.0) : std::nullopt;
    }
    if (meshOf(c.node))
        return std::nullopt;
    std::optional<double> best;
    eachEdge(box, [&](const glm::dvec3& a, const glm::dvec3& b) {
        const auto sa = c.view.project(a), sb = c.view.project(b);
        if (sa && sb)
            if (const double d = segmentDistance(c.a, *sa, *sb); !best || d < *best)
                best = d;
    });
    return best;
}

std::optional<double> surface(const drawOverrides::PickContext& c)
{
    const scene::MeshPtr mesh = meshOf(c.node);
    const auto rm = mesh ? renderMeshFor(mesh) : nullptr;
    if (!rm)
        return std::nullopt;
    glm::dvec3 origin, dir;
    c.view.ray(c.a, origin, dir);
    const auto hit = raycast(*rm, c.world, origin, dir);
    return hit ? std::optional<double>(hit->distance) : std::nullopt;
}

} // namespace

drawOverrides::DrawOverride drawOverrides::standInOverride()
{
    return {.id = "lila.standIn", .nodeType = scene::standIns::kType, .draw = draw, .pick = pick, .bounds = boundsOf, .surface = surface};
}
} // namespace lila::ui
