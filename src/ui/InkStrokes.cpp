#include "ui/InkStrokes.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "render/RenderMesh.h"
#include "scene/Graph.h"
#include "scene/Ink.h"
#include "scene/MeshNodes.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>

namespace lila::ui::inkStrokes
{
namespace
{
/** Placements past this many in one draw are left without strokes (a scatter's thousands would stall the frame). */
constexpr size_t kMaxPlacements = 512;

struct CacheKey
{
    const void* source;
    double creaseAngle;
    uint8_t flags;
    auto operator<=>(const CacheKey&) const = default;
};

struct Cached
{
    std::weak_ptr<const void> alive;
    std::shared_ptr<const geo::ink::StrokeMesh> mesh;
};

std::map<CacheKey, Cached>& cache()
{
    static std::map<CacheKey, Cached> c;
    return c;
}

uint8_t flagsOf(const geo::ink::StrokeOptions& o)
{
    return uint8_t((o.creases ? 1 : 0) | (o.borders ? 2 : 0) | (o.marked ? 4 : 0));
}

/** The draw's stroke mesh: from the node's own mesh when the draw is it (marked edges included), else its triangles. */
std::shared_ptr<const geo::ink::StrokeMesh> strokeMesh(scene::Graph& g, const render::MeshDraw& d, const geo::ink::StrokeOptions& o)
{
    std::shared_ptr<const void> source;
    const geo::Mesh* mesh = nullptr;
    if (const scene::Node* n = d.node ? g.node(scene::NodeId(d.node)) : nullptr; n && n->type().isA("mesh") && (!d.instances || d.instances->empty()))
        if (const scene::MeshPtr& m = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh); m && m->numFaces() > 0)
        {
            mesh = m.get();
            source = m;
        }
    const render::RenderMesh* rm = d.mesh.get();
    if (!mesh)
    {
        if (!rm || rm->dynamic || rm->shareVertices || rm->vertices.empty())
            return nullptr;
        source = d.mesh;
    }
    const CacheKey key{source.get(), o.creaseAngle, flagsOf(o)};
    auto& c = cache();
    if (auto it = c.find(key); it != c.end() && !it->second.alive.expired())
        return it->second.mesh;
    std::erase_if(c, [](const auto& e) { return e.second.alive.expired(); });
    std::shared_ptr<const geo::ink::StrokeMesh> built;
    if (mesh)
        built = geo::ink::prepare(*mesh, o);
    else
    {
        std::vector<glm::vec3> positions(rm->vertices.size()), normals(rm->vertices.size());
        for (size_t i = 0; i < positions.size(); ++i)
        {
            positions[i] = rm->vertices[i].pos;
            normals[i] = rm->vertices[i].normal;
        }
        built = geo::ink::prepareTriangles(positions, normals, rm->indices, o);
    }
    c[key] = {source, built};
    return built;
}

struct View
{
    glm::dmat4 viewProj;
    glm::dvec3 eye, right, up, forward;
    bool ortho;
    double proj11;
    glm::dvec2 pixels;
};

/** World units per device pixel at p. */
double worldPerPixel(const View& v, const glm::dvec3& p)
{
    const double depth = v.ortho ? 1.0 : std::max(glm::dot(p - v.eye, v.forward), 1e-6);
    return 2.0 * depth / (v.proj11 * v.pixels.y);
}

struct Projected
{
    glm::dvec3 world;
    glm::dvec2 screen; // device pixels, y up
    double along;      // pixels from the stroke's start
};

void emitQuad(std::vector<render::LineVertex>& out, const glm::dvec3& a0, const glm::dvec3& a1, const glm::dvec3& b0, const glm::dvec3& b1,
              const glm::vec4& ca0, const glm::vec4& ca1, const glm::vec4& cb0, const glm::vec4& cb1)
{
    out.push_back({a0, ca0});
    out.push_back({a1, ca1});
    out.push_back({b1, cb1});
    out.push_back({a0, ca0});
    out.push_back({b1, cb1});
    out.push_back({b0, cb0});
}

/** A run of projected points as a ribbon: a core of the given half widths with a one-pixel feather each side. */
void ribbon(const std::vector<Projected>& run, const std::vector<double>& half, const View& v, glm::vec4 color, std::vector<render::LineVertex>& out)
{
    const size_t n = run.size();
    if (n < 2)
        return;
    std::vector<glm::dvec2> normal(n);
    for (size_t i = 0; i < n; ++i)
    {
        const glm::dvec2 prev = i > 0 ? run[i].screen - run[i - 1].screen : run[1].screen - run[0].screen;
        const glm::dvec2 next = i + 1 < n ? run[i + 1].screen - run[i].screen : prev;
        const auto unit = [](glm::dvec2 d) {
            const double l = glm::length(d);
            return l > 1e-9 ? d / l : glm::dvec2(1.0, 0.0);
        };
        const glm::dvec2 t = unit(unit(prev) + unit(next));
        const glm::dvec2 segN(-unit(next).y, unit(next).x);
        glm::dvec2 m(-t.y, t.x);
        // Miter, limited so sharp turns do not spike.
        m /= std::max(glm::dot(m, segN), 0.5);
        normal[i] = m;
    }
    std::vector<glm::dvec3> in(n), out0(n), out1(n), feather0(n), feather1(n);
    std::vector<float> alpha(n);
    for (size_t i = 0; i < n; ++i)
    {
        double h = half[i];
        alpha[i] = color.a;
        // Below a pixel wide the line keeps a pixel and fades instead, which reads as thinner without breaking up.
        if (h < 0.5)
        {
            alpha[i] *= float(std::max(h, 0.0) * 2.0);
            h = 0.5;
        }
        const double wpp = worldPerPixel(v, run[i].world);
        const glm::dvec3 dir = (v.right * normal[i].x + v.up * normal[i].y) * wpp;
        out0[i] = run[i].world + dir * h;
        out1[i] = run[i].world - dir * h;
        feather0[i] = run[i].world + dir * (h + 1.0);
        feather1[i] = run[i].world - dir * (h + 1.0);
    }
    for (size_t i = 0; i + 1 < n; ++i)
    {
        const glm::vec4 c0(glm::vec3(color), alpha[i]), c1(glm::vec3(color), alpha[i + 1]);
        const glm::vec4 z0(glm::vec3(color), 0.0f), z1 = z0;
        emitQuad(out, out1[i], out0[i], out1[i + 1], out0[i + 1], c0, c0, c1, c1);
        emitQuad(out, out0[i], feather0[i], out0[i + 1], feather0[i + 1], c0, z0, c1, z1);
        emitQuad(out, feather1[i], out1[i], feather1[i + 1], out1[i + 1], z0, c0, z1, c1);
    }
}

/** The stroke projected, split where it passes behind the camera. */
std::vector<std::vector<Projected>> project(const geo::ink::Stroke& s, const View& v)
{
    std::vector<std::vector<Projected>> runs(1);
    double along = 0.0;
    const size_t n = s.points.size() + (s.closed ? 1 : 0);
    for (size_t i = 0; i < n; ++i)
    {
        const glm::dvec3 p = s.points[i % s.points.size()];
        const glm::dvec4 clip = v.viewProj * glm::dvec4(p, 1.0);
        if (clip.w <= 1e-6)
        {
            if (!runs.back().empty())
                runs.emplace_back();
            continue;
        }
        const glm::dvec2 screen = (glm::dvec2(clip) / clip.w * 0.5 + 0.5) * v.pixels;
        if (!runs.back().empty())
            along += glm::length(screen - runs.back().back().screen);
        runs.back().push_back({p, screen, along});
    }
    return runs;
}

/** Cuts a run into dashes of dash pixels with gap pixels between, by distance along the whole stroke. */
std::vector<std::vector<Projected>> dashes(const std::vector<Projected>& run, double dash, double gap)
{
    if (dash <= 0.0 || run.size() < 2)
        return {run};
    const double period = dash + std::max(gap, 0.0);
    std::vector<std::vector<Projected>> out;
    const auto on = [&](double s) { return std::fmod(s, period) < dash; };
    const auto lerp = [](const Projected& a, const Projected& b, double t) {
        return Projected{a.world + (b.world - a.world) * t, a.screen + (b.screen - a.screen) * t, a.along + (b.along - a.along) * t};
    };
    std::vector<Projected> cur;
    if (on(run[0].along))
        cur.push_back(run[0]);
    for (size_t i = 0; i + 1 < run.size(); ++i)
    {
        const Projected& a = run[i];
        const Projected& b = run[i + 1];
        const double len = b.along - a.along;
        // Every dash boundary inside this segment.
        double next = (std::floor(a.along / period) * period);
        std::vector<double> cuts;
        for (double edge = next; edge < b.along; edge += period)
        {
            if (edge > a.along)
                cuts.push_back(edge);
            if (edge + dash > a.along && edge + dash < b.along)
                cuts.push_back(edge + dash);
        }
        std::ranges::sort(cuts);
        for (double c : cuts)
        {
            const Projected p = lerp(a, b, len > 0.0 ? (c - a.along) / len : 0.0);
            if (!cur.empty())
            {
                cur.push_back(p);
                out.push_back(std::move(cur));
                cur.clear();
            }
            else
                cur.push_back(p);
        }
        if (!cur.empty())
            cur.push_back(b);
    }
    if (cur.size() > 1)
        out.push_back(std::move(cur));
    return out;
}

void strokeRibbons(const geo::ink::Stroke& stroke, const Style& st, const View& v, render::FrameState& s)
{
    for (const std::vector<Projected>& run : project(stroke, v))
    {
        if (run.size() < 2)
            continue;
        const double length = run.back().along;
        std::vector<double> half(run.size());
        const auto halfAt = [&](double along) {
            double f = 1.0;
            if (st.taper > 0.0f && !stroke.closed && length > 0.0)
                f = std::clamp(std::min(along, length - along) / (double(st.taper) * length), 0.0, 1.0);
            return 0.5 * double(st.width) * f;
        };
        const auto widths = [&](const std::vector<Projected>& r) {
            std::vector<double> h(r.size());
            for (size_t i = 0; i < r.size(); ++i)
                h[i] = halfAt(r[i].along);
            return h;
        };
        for (const std::vector<Projected>& d : dashes(run, st.dash, st.gap))
            ribbon(d, widths(d), v, st.color, s.inkStrokes);
        if (st.hidden == Style::Hidden::Off)
            continue;
        glm::vec4 faint = st.color;
        faint.a *= st.hiddenOpacity;
        const double dash = st.hidden == Style::Hidden::Dashed ? std::max(double(st.width) * 3.0, 4.0) : 0.0;
        for (const std::vector<Projected>& d : dashes(run, dash, dash * 0.7))
            ribbon(d, widths(d), v, faint, s.inkHidden);
    }
}
} // namespace

Style styleOf(const scene::Node& n)
{
    namespace ik = scene::ink;
    Style st;
    st.options.silhouettes = n.as<bool>(ik::kStrokeSilhouettes);
    st.options.creases = n.as<bool>(ik::kStrokeCreases);
    st.options.borders = n.as<bool>(ik::kStrokeBorders);
    st.options.marked = n.as<bool>(ik::kStrokeMarked);
    st.options.creaseAngle = n.as<double>(ik::kStrokeCreaseAngle);
    st.width = float(n.as<double>(ik::kStrokeWidth));
    st.taper = float(n.as<double>(ik::kStrokeTaper));
    st.color = glm::vec4(glm::vec3(n.as<glm::dvec3>(ik::kColor)), float(n.as<double>(ik::kOpacity)));
    st.hidden = Style::Hidden(std::clamp<int64_t>(n.as<int64_t>(ik::kHiddenLines), 0, 2));
    st.hiddenOpacity = float(n.as<double>(ik::kHiddenOpacity));
    st.dash = float(n.as<double>(ik::kDashLength));
    st.gap = float(n.as<double>(ik::kGapLength));
    return st;
}

std::vector<geo::ink::Stroke> worldStrokes(scene::Graph& g, const render::MeshDraw& d, const glm::dmat4& world, const geo::ink::StrokeOptions& o,
                                           const glm::dvec3& eye, bool ortho, const glm::dvec3& viewDir)
{
    std::shared_ptr<const geo::ink::StrokeMesh> sm = strokeMesh(g, d, o);
    if (!sm)
        return {};
    const glm::dmat4 inv = glm::inverse(world);
    const glm::dvec3 eyeObject(inv * glm::dvec4(eye, 1.0));
    const glm::dvec3 dirObject = glm::dmat3(inv) * viewDir;
    std::vector<geo::ink::Stroke> out = geo::ink::strokes(*sm, o, eyeObject, ortho, dirObject);
    const glm::dmat3 normalMatrix = glm::transpose(glm::dmat3(inv));
    for (geo::ink::Stroke& s : out)
    {
        for (glm::dvec3& p : s.points)
            p = glm::dvec3(world * glm::dvec4(p, 1.0));
        for (glm::dvec3& n : s.normals)
            n = glm::normalize(normalMatrix * n + glm::dvec3(1e-12));
    }
    return out;
}

void build(render::FrameState& s, scene::Graph& g, const std::vector<Entry>& entries, glm::vec2 pixels)
{
    LILA_ZONE();
    if (entries.empty() || pixels.x < 1.0f || pixels.y < 1.0f)
        return;
    const glm::dmat4 camera = glm::inverse(s.view);
    View v;
    v.viewProj = s.proj * s.view;
    v.eye = glm::dvec3(camera[3]);
    v.right = glm::normalize(glm::dvec3(camera[0]));
    v.up = glm::normalize(glm::dvec3(camera[1]));
    v.forward = -glm::normalize(glm::dvec3(camera[2]));
    v.ortho = s.proj[3][3] != 0.0;
    v.proj11 = std::abs(s.proj[1][1]);
    v.pixels = glm::dvec2(pixels);
    bool skipped = false;
    float widest = 0.0f;
    for (const Entry& e : entries)
        widest = std::max(widest, e.style->width);
    // A ribbon reaches half its width past the silhouette, over a surface curving toward the camera.
    s.inkStrokePull = 2.0f + 0.5f * widest;
    for (const Entry& e : entries)
    {
        const render::MeshDraw& d = *e.draw;
        std::vector<glm::dmat4> placements;
        if (d.instances && !d.instances->empty())
        {
            skipped = skipped || d.instances->size() > kMaxPlacements;
            for (size_t i = 0; i < std::min(d.instances->size(), kMaxPlacements); ++i)
                placements.push_back(d.world * glm::dmat4((*d.instances)[i]));
        }
        else
            placements.push_back(d.world);
        for (const glm::dmat4& world : placements)
            for (const geo::ink::Stroke& stroke : worldStrokes(g, d, world, e.style->options, v.eye, v.ortho, v.forward))
                strokeRibbons(stroke, *e.style, v, s);
    }
    if (skipped)
    {
        static std::once_flag once;
        std::call_once(once, [] { log::warn("ink: strokes draw on the first {} placements of an instanced mesh only", kMaxPlacements); });
    }
}
} // namespace lila::ui::inkStrokes
