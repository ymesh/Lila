#include "particles/ParticleNodes.h"
#include "particles/Particles.h"

#include "core/Profile.h"
#include "geo/Bvh.h"
#include "gn/Field.h"
#include "gn/NodesCommon.h"
#include "gn/Volume.h"
#include "scene/Simulation.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <array>
#include <limits>
#include <numeric>
#include <unordered_map>

namespace lila::particles
{
using namespace gn;
using namespace gn::nodes;
using Detail = std::map<std::string, std::vector<double>>;

namespace
{
constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
constexpr const char* kCategory = "Particles";
const std::string kWetKey = "particles.wet";

template <class F> void parallel(size_t n, F&& body)
{
    if (n > 1024)
        tbb::parallel_for(size_t(0), n, body);
    else
        for (size_t k = 0; k < n; ++k)
            body(k);
}

/** Step length inside a simulation zone; one frame elsewhere, so a node previewed outside a zone still moves. */
double stepOf(const ExecContext& c)
{
    if (c.env.stepSeconds > 0.0)
        return c.env.stepSeconds;
    return 1.0 / std::max(1.0, scene::sim::framesPerSecond());
}

/** The particles and detail of a geometry, editable, and how to hand them back. */
struct Work
{
    explicit Work(const GeometryPtr& g) : source(g)
    {
        mesh = g->points ? *g->points : geo::Mesh();
        detail = g->detail ? *g->detail : Detail();
    }

    GeometryPtr result()
    {
        Geometry out = *source;
        out.points = std::make_shared<const geo::Mesh>(std::move(mesh));
        out.detail = std::make_shared<const Detail>(std::move(detail));
        return makeGeometry(std::move(out));
    }

    double value(const std::string& key, double def = 0.0) const
    {
        auto it = detail.find(key);
        return it == detail.end() || it->second.empty() ? def : it->second[0];
    }
    void set(const std::string& key, double v) { detail[key] = {v}; }

    GeometryPtr source;
    geo::Mesh mesh;
    Detail detail;
};

std::vector<uint8_t> selectionOf(const ExecContext& c, const geo::Mesh& m)
{
    FieldContext ctx = FieldContext::forPoints(m);
    return expand<uint8_t>(evaluate(c.field("selection"), ctx, T::Bool), ctx.size);
}

std::vector<double> floatsOf(const ExecContext& c, std::string_view socket, const geo::Mesh& m)
{
    return evaluateAll<double>(c.field(socket), FieldContext::forPoints(m));
}

std::vector<D3> vectorsOf(const ExecContext& c, std::string_view socket, const geo::Mesh& m)
{
    return evaluateAll<D3>(c.field(socket), FieldContext::forPoints(m));
}

/** A collider mesh with its tree and triangle points, shared between the nodes reading it in one step. */
struct Collider
{
    std::shared_ptr<const geo::Mesh> mesh;
    geo::MeshBvh bvh;
    std::vector<geo::Index> triPoints; // 3 per triangle

    glm::dvec3 at(geo::Index tri, const glm::dvec3& b) const
    {
        const geo::Index* t = &triPoints[size_t(tri) * 3];
        return mesh->position(t[0]) * b.x + mesh->position(t[1]) * b.y + mesh->position(t[2]) * b.z;
    }
    glm::dvec3 normal(geo::Index tri) const
    {
        const geo::Index* t = &triPoints[size_t(tri) * 3];
        glm::dvec3 n = glm::cross(mesh->position(t[1]) - mesh->position(t[0]), mesh->position(t[2]) - mesh->position(t[0]));
        const double len = glm::length(n);
        return len > 1e-20 ? n / len : glm::dvec3(0, 1, 0);
    }
    /** The same surface point on the collider's previous points, when it had as many. */
    glm::dvec3 previous(geo::Index tri, const glm::dvec3& b, const std::vector<double>& prev) const
    {
        if (prev.size() != size_t(mesh->numPoints()) * 3)
            return at(tri, b);
        const geo::Index* t = &triPoints[size_t(tri) * 3];
        auto p = [&](geo::Index i) { return glm::dvec3(prev[size_t(i) * 3], prev[size_t(i) * 3 + 1], prev[size_t(i) * 3 + 2]); };
        return p(t[0]) * b.x + p(t[1]) * b.y + p(t[2]) * b.z;
    }
};

std::shared_ptr<const Collider> colliderOf(const GeometryPtr& g)
{
    if (!g || !g->mesh || g->mesh->numFaces() == 0)
    {
        if (g && g->instances && g->instances->size())
        {
            Geometry r = realize(*g);
            if (r.mesh && r.mesh->numFaces())
                return colliderOf(makeGeometry(std::move(r)));
        }
        return nullptr;
    }
    static std::mutex mutex;
    static std::vector<std::pair<std::weak_ptr<const geo::Mesh>, std::shared_ptr<const Collider>>> cache;
    {
        std::lock_guard lock(mutex);
        for (auto& [w, c] : cache)
            if (!w.expired() && w.lock() == g->mesh)
                return c;
    }
    auto c = std::make_shared<Collider>();
    c->mesh = g->mesh;
    c->bvh.build(*g->mesh);
    const geo::Triangulation& tris = c->bvh.triangles();
    c->triPoints.resize(tris.corners.size());
    for (size_t k = 0; k < tris.corners.size(); ++k)
        c->triPoints[k] = g->mesh->cornerPoint(tris.corners[k]);
    std::lock_guard lock(mutex);
    std::erase_if(cache, [](const auto& e) { return e.first.expired(); });
    if (cache.size() > 16)
        cache.erase(cache.begin());
    cache.emplace_back(g->mesh, c);
    return c;
}

std::vector<double> flatPositions(const geo::Mesh& m)
{
    std::vector<double> out;
    out.reserve(size_t(m.numPoints()) * 3);
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
        {
            const glm::dvec3& q = m.position(p);
            out.insert(out.end(), {q.x, q.y, q.z});
        }
    return out;
}

/** Area-weighted point normals of a compact mesh; loose points read a "normal"/"N" attribute or +Y. */
std::vector<D3> pointNormals(const geo::Mesh& m)
{
    std::vector<D3> n(m.pointCapacity(), D3(0.0));
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
        {
            const D3 a = m.faceAreaVector(f);
            m.forEachFaceCorner(f, [&](geo::Index c) { n[m.cornerPoint(c)] += a; });
        }
    std::span<const glm::vec3> given = m.pointAttrs().get<glm::vec3>("N");
    if (given.empty())
        given = m.pointAttrs().get<glm::vec3>("normal");
    for (size_t p = 0; p < n.size(); ++p)
    {
        const double len = glm::length(n[p]);
        if (len > 1e-20)
            n[p] /= len;
        else
            n[p] = p < given.size() && glm::length(given[p]) > 0.0f ? glm::normalize(D3(given[p])) : D3(0, 1, 0);
    }
    return n;
}

/** Index of the first cumulative weight above u * total (binary search). */
size_t pick(const std::vector<double>& cdf, double u)
{
    const double target = u * cdf.back();
    size_t k = size_t(std::upper_bound(cdf.begin(), cdf.end(), target) - cdf.begin());
    return std::min(k, cdf.size() - 1);
}

/** Records the particles about to be removed as death events, read by Spawn on Event. */
void recordDeaths(Work& w, Cloud& cl, std::span<const uint8_t> keep)
{
    std::vector<double>& pos = w.detail[detail::kDeathPos];
    std::vector<double>& vel = w.detail[detail::kDeathVel];
    std::vector<double>& ids = w.detail[detail::kDeathId];
    std::vector<double>& col = w.detail[detail::kDeathColor];
    std::vector<double>& scl = w.detail[detail::kDeathScale];
    std::vector<double>& gens = w.detail[detail::kDeathGeneration];
    std::span<const int32_t> generation = w.mesh.pointAttrs().get<int32_t>(attr::kGeneration);
    for (size_t k = 0; k < cl.size(); ++k)
        if (!keep[k])
        {
            pos.insert(pos.end(), {cl.P[k].x, cl.P[k].y, cl.P[k].z});
            vel.insert(vel.end(), {cl.v[k].x, cl.v[k].y, cl.v[k].z});
            ids.push_back(cl.id[k]);
            col.insert(col.end(), {cl.Cd[k].x, cl.Cd[k].y, cl.Cd[k].z});
            scl.push_back(cl.pscale[k]);
            gens.push_back(k < generation.size() ? generation[k] : 0);
        }
}

void clearDeaths(Work& w)
{
    for (const char* key : {detail::kDeathPos, detail::kDeathVel, detail::kDeathId, detail::kDeathColor, detail::kDeathScale, detail::kDeathGeneration})
        w.detail.erase(key);
}

/** Inside a closed mesh: an odd number of crossings along +X. */
bool inside(const Collider& c, const D3& p)
{
    int hits = 0;
    D3 o = p;
    const D3 dir(1.0, 1e-4, 2e-4);
    for (int guard = 0; guard < 64; ++guard)
    {
        geo::BvhHit h;
        if (!c.bvh.raycast(o, dir, h))
            break;
        ++hits;
        o = h.point + glm::normalize(dir) * 1e-6;
    }
    return hits % 2 == 1;
}

// ---------------------------------------------------------------- Emit

/** Multiplies emission weights by a named attribute of the emitter, read on the weights' domain, when it has one. */
void applyMask(std::vector<double>& weights, const FieldContext& ctx, const std::string& name)
{
    if (name.empty() || !readAttribute(ctx, name, nullptr))
        return;
    std::vector<double> mask = evaluateAll<double>(attributeField(name, T::Float), ctx);
    for (size_t k = 0; k < weights.size() && k < mask.size(); ++k)
        weights[k] *= std::max(0.0, mask[k]);
}

struct Spawn
{
    D3 position, velocity, normal;
    double sub = 1.0; // fraction of the step left after the particle is born
};

/** Where new particles come from: positions now and a step ago, to emit between them. */
struct Source
{
    enum class Kind
    {
        Points,
        Faces,
        Volume,
        Curve,
    } kind = Kind::Points;
    std::shared_ptr<const geo::Mesh> mesh; // points or faces
    std::vector<double> prev;              // flat previous point positions, empty when unknown
    std::vector<double> cdf;               // over points, triangles or curve segments
    std::vector<D3> normals;
    std::shared_ptr<const Collider> surface;
    std::vector<D3> curvePoints, curveTangents;
    D3 boundsMin{0.0}, boundsMax{0.0};

    D3 prevPoint(geo::Index p) const
    {
        if (prev.size() != size_t(mesh->pointCapacity()) * 3)
            return mesh->position(p);
        return {prev[size_t(p) * 3], prev[size_t(p) * 3 + 1], prev[size_t(p) * 3 + 2]};
    }
};

void emitNode()
{
    registerDecl({
        .type = "ParticleEmit",
        .label = "Emit Particles",
        .category = kCategory,
        .doc = "Adds particles from a source: its points, faces (area weighted), inside its volume, or along its curves. Rate is per "
               "second and can be driven (a morph weight, a cry attribute). A burst adds a number at one frame. New particles are "
               "spread through the step between where the source was and where it is, so fast emitters leave an even stream, and "
               "can take on the source's own motion. Density weights where they come from (an attribute, a vertex colour, a "
               "texture). Place it inside a Simulation zone.",
        .props = {prop("source", {"faces", "points", "volume", "curve"}, "faces",
                       "faces: anywhere on the surface, by area. points: at the source's points. volume: inside the closed mesh. "
                       "curve: along the curves."),
                  prop("direction", {"normal", "direction"}, "normal",
                       "normal: along the surface normal (or a point's normal attribute). direction: along Direction.")},
        .sockets = {.inputs = {geoIn("geometry", "The particles so far."), geoIn("emitter", "Where particles come from."),
                               bounded(in("rate", T::Float, 50.0, "Particles per second. Drive it to gate emission."), 0.0),
                               bounded(in("burst", T::Int, 0, "Particles added at once on Burst Frame."), 0, 10000000),
                               in("burstFrame", T::Int, 2, "Frame the burst happens on. A Simulation zone's start frame is its first state, so a burst there never steps."),
                               fin("density", T::Float, 1.0, Implicit::None,
                                   "Weight per source point or face: emission follows it, none where it is 0."),
                               bounded(in("lifetime", T::Float, 2.0, "Seconds a particle lives."), 0.0),
                               bounded(in("lifetimeRandom", T::Float, 0.0, "Fraction of Lifetime taken off at random."), 0.0, 1.0),
                               in("speed", T::Float, 10.0, "Initial speed along the direction."),
                               bounded(in("speedRandom", T::Float, 0.0, "Fraction of Speed varied at random."), 0.0, 1.0),
                               in("directionVector", T::Vector, vec(0, 1, 0), "Direction, when Direction is set to direction."),
                               bounded(in("spread", T::Float, 0.0, "Cone half-angle around the direction, degrees."), 0.0, 180.0),
                               in("inherit", T::Float, 0.0, "Share of the emitter's own velocity the particle takes (1 = all)."),
                               bounded(in("size", T::Float, 1.0, "Radius (pscale)."), 0.0),
                               bounded(in("sizeRandom", T::Float, 0.0, "Fraction of Size varied at random."), 0.0, 1.0),
                               bounded(in("mass", T::Float, 1.0), 1e-9),
                               in("color", T::Color, json::array({1, 1, 1, 1})),
                               bounded(in("colorRandom", T::Float, 0.0, "How far each particle's colour moves toward a random one."), 0.0, 1.0),
                               bounded(in("spin", T::Float, 0.0, "Largest angular velocity, radians per second, around a random axis."), 0.0),
                               in("maskAttribute", T::String, "",
                                  "A point or face attribute of the emitter that weights emission like Density, when it has one: paint "
                                  "it where particles should come from (eye corners). Ignored when missing."),
                               bounded(in("maxParticles", T::Int, 1000000, "Emission stops while this many are alive."), 0, 100000000),
                               in("seed", T::Int, 0)},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                const double dt = stepOf(c), t = c.env.time;
                const std::string key = "emit." + c.node.name;
                GeometryPtr em = c.geometry("emitter");
                Source src;
                const std::string kind = c.prop("source");
                src.kind = kind == "points" ? Source::Kind::Points : kind == "volume" ? Source::Kind::Volume : kind == "curve" ? Source::Kind::Curve : Source::Kind::Faces;
                if (src.kind == Source::Kind::Points)
                    src.mesh = em->points && em->points->numPoints() ? em->points : em->mesh;
                else if (src.kind != Source::Kind::Curve)
                    src.mesh = em->mesh;

                // How many: an accumulator carries fractions across steps, so 12 per second at 24 fps is one every other frame.
                double acc = w.value(key + ".acc") + std::max(0.0, c.f("rate")) * dt;
                int64_t count = int64_t(std::floor(acc));
                acc -= double(count);
                const double fps = std::max(1.0, scene::sim::framesPerSecond());
                const double burstTime = double(c.i("burstFrame")) / fps;
                if (burstTime > t - dt + 1e-9 && burstTime <= t + 1e-9)
                    count += std::max<int64_t>(0, c.i("burst"));
                w.set(key + ".acc", acc);

                Cloud cl(w.mesh);
                const int64_t room = std::max<int64_t>(0, c.i("maxParticles") - int64_t(cl.size()));
                count = std::min(count, room);

                std::vector<Spawn> spawns;
                bool haveSource = false;
                if (src.kind == Source::Kind::Curve)
                {
                    if (em->curves && em->curves->numPoints() > 1)
                    {
                        CurveSet ev = em->curves->evaluated();
                        src.cdf.clear();
                        double total = 0.0;
                        for (size_t cv = 0; cv < ev.numCurves(); ++cv)
                        {
                            std::span<const D3> pts = ev.curvePoints(cv);
                            for (size_t k = 0; k + 1 < pts.size(); ++k)
                            {
                                total += glm::length(pts[k + 1] - pts[k]);
                                src.cdf.push_back(total);
                                src.curvePoints.push_back(pts[k]);
                                src.curveTangents.push_back(pts[k + 1] - pts[k]);
                            }
                        }
                        haveSource = total > 0.0;
                    }
                }
                else if (src.mesh && src.mesh->numPoints())
                {
                    src.prev = w.detail[key + ".prev"];
                    if (src.kind == Source::Kind::Points)
                    {
                        FieldContext ctx = src.mesh->numFaces() ? FieldContext::forMesh(*src.mesh, Domain::Point) : FieldContext::forPoints(*src.mesh);
                        std::vector<double> dens = evaluateAll<double>(c.field("density"), ctx);
                        applyMask(dens, ctx, c.s("maskAttribute"));
                        src.normals = pointNormals(*src.mesh);
                        double total = 0.0;
                        src.cdf.resize(dens.size());
                        for (size_t k = 0; k < dens.size(); ++k)
                            src.cdf[k] = total += std::max(0.0, dens[k]);
                        haveSource = total > 0.0;
                    }
                    else if (src.mesh->numFaces())
                    {
                        src.surface = colliderOf(makeGeometry(Geometry{.mesh = src.mesh}));
                        if (src.kind == Source::Kind::Faces)
                        {
                            const FieldContext faces = FieldContext::forMesh(*src.mesh, Domain::Face);
                            std::vector<double> dens = evaluateAll<double>(c.field("density"), faces);
                            applyMask(dens, faces, c.s("maskAttribute"));
                            const geo::Triangulation& tris = src.surface->bvh.triangles();
                            src.cdf.resize(tris.faces.size());
                            double total = 0.0;
                            for (size_t tri = 0; tri < tris.faces.size(); ++tri)
                            {
                                const geo::Index* tp = &src.surface->triPoints[tri * 3];
                                const D3 a = src.mesh->position(tp[0]), b = src.mesh->position(tp[1]), d = src.mesh->position(tp[2]);
                                const size_t f = size_t(tris.faces[tri]);
                                const double weight = f < dens.size() ? std::max(0.0, dens[f]) : 1.0;
                                src.cdf[tri] = total += 0.5 * glm::length(glm::cross(b - a, d - a)) * weight;
                            }
                            haveSource = total > 0.0;
                        }
                        else
                        {
                            geo::Bounds bb = src.mesh->bounds();
                            src.boundsMin = bb.min;
                            src.boundsMax = bb.max;
                            haveSource = bb.valid();
                        }
                    }
                    w.detail[key + ".prev"] = flatPositions(*src.mesh);
                }

                const uint32_t seed = uint32_t(c.i("seed"));
                int64_t nextId = int64_t(w.value(detail::kNextId));
                if (haveSource && count > 0)
                {
                    spawns.resize(size_t(count));
                    parallel(spawns.size(), [&](size_t k) {
                        const uint32_t pid = uint32_t(nextId + int64_t(k));
                        auto r = [&](uint32_t salt) { return random01(pid, seed, salt); };
                        Spawn& s = spawns[k];
                        // Spread evenly through the step, jittered within each slot.
                        const double u = (double(k) + r(1)) / double(count);
                        s.sub = 1.0 - u;
                        switch (src.kind)
                        {
                        case Source::Kind::Points:
                        {
                            const geo::Index p = geo::Index(pick(src.cdf, r(2)));
                            const D3 now = src.mesh->position(p), before = src.prevPoint(p);
                            s.position = glm::mix(before, now, u);
                            s.velocity = (now - before) / dt;
                            s.normal = src.normals[p];
                            break;
                        }
                        case Source::Kind::Faces:
                        {
                            const geo::Index tri = geo::Index(pick(src.cdf, r(2)));
                            double b1 = r(3), b2 = r(4);
                            if (b1 + b2 > 1.0)
                            {
                                b1 = 1.0 - b1;
                                b2 = 1.0 - b2;
                            }
                            const D3 bary(1.0 - b1 - b2, b1, b2);
                            const D3 now = src.surface->at(tri, bary), before = src.surface->previous(tri, bary, src.prev);
                            s.position = glm::mix(before, now, u);
                            s.velocity = (now - before) / dt;
                            s.normal = src.surface->normal(tri);
                            break;
                        }
                        case Source::Kind::Volume:
                        {
                            s.position = glm::mix(src.boundsMin, src.boundsMax, D3(r(2), r(3), r(4)));
                            for (uint32_t tries = 0; tries < 32 && !inside(*src.surface, s.position); ++tries)
                                s.position = glm::mix(src.boundsMin, src.boundsMax, D3(r(10 + tries * 3), r(11 + tries * 3), r(12 + tries * 3)));
                            s.velocity = D3(0.0);
                            s.normal = D3(0, 1, 0);
                            break;
                        }
                        case Source::Kind::Curve:
                        {
                            const size_t seg = pick(src.cdf, r(2));
                            const double before = seg ? src.cdf[seg - 1] : 0.0;
                            const double len = src.cdf[seg] - before;
                            const double along = len > 0.0 ? std::clamp((r(2) * src.cdf.back() - before) / len, 0.0, 1.0) : 0.0;
                            s.position = src.curvePoints[seg] + src.curveTangents[seg] * along;
                            s.velocity = D3(0.0);
                            const D3 tng = glm::length(src.curveTangents[seg]) > 0.0 ? glm::normalize(src.curveTangents[seg]) : D3(1, 0, 0);
                            s.normal = std::abs(tng.y) < 0.99 ? glm::normalize(glm::cross(glm::cross(tng, D3(0, 1, 0)), tng)) : D3(1, 0, 0);
                            if (glm::dot(s.normal, D3(0, 1, 0)) < 0.0)
                                s.normal = -s.normal;
                            break;
                        }
                        }
                    });
                }

                const size_t first = cl.size();
                w.mesh.reserve(first + spawns.size(), 0, 0, 0);
                for (const Spawn& s : spawns)
                    w.mesh.addPoint(s.position);
                // Collide traces new particles from where they were born, not from where the step's head start put them.
                std::span<glm::vec3> prev = w.mesh.pointAttrs().getOrAdd<glm::vec3>(attr::kPrev);
                std::span<bool> fresh = w.mesh.pointAttrs().getOrAdd<bool>(attr::kFresh);
                for (size_t k = 0; k < spawns.size(); ++k)
                {
                    prev[first + k] = glm::vec3(spawns[k].position);
                    fresh[first + k] = true;
                }
                cl.rebind();
                const double life = c.f("lifetime"), lifeRand = c.f("lifetimeRandom"), speed = c.f("speed"), speedRand = c.f("speedRandom");
                const double spread = c.f("spread") * kDegToRad, inherit = c.f("inherit"), size = c.f("size"), sizeRand = c.f("sizeRandom");
                const double mass = c.f("mass"), colorRandom = c.f("colorRandom"), spin = c.f("spin");
                const glm::dvec4 color = evaluateSingle<glm::dvec4>(c.field("color"));
                const bool useNormal = c.prop("direction") == "normal";
                const D3 dirVec = c.v("directionVector");
                parallel(spawns.size(), [&](size_t k) {
                    const size_t i = first + k;
                    const uint32_t pid = uint32_t(nextId + int64_t(k));
                    auto r = [&](uint32_t salt) { return random01(pid, seed, salt); };
                    const Spawn& s = spawns[k];
                    const D3 axis = useNormal ? s.normal : dirVec;
                    const D3 dir = coneDirection(axis, spread, r(5), r(6));
                    const D3 vel = dir * (speed * (1.0 - speedRand * r(7))) + s.velocity * inherit;
                    const double age = s.sub * dt;
                    cl.id[i] = int32_t(pid);
                    cl.state[i] = int32_t(State::Free);
                    cl.v[i] = glm::vec3(vel);
                    cl.P[i] = s.position + vel * age;
                    cl.age[i] = float(age);
                    cl.lifetime[i] = float(life * (1.0 - lifeRand * r(8)));
                    cl.pscale[i] = float(size * (1.0 - sizeRand * r(9)));
                    cl.mass[i] = float(mass);
                    cl.Cd[i] = glm::vec3(glm::mix(glm::dvec3(color), D3(r(10), r(11), r(12)), colorRandom));
                    cl.alpha[i] = float(color.a);
                    if (spin > 0.0)
                        cl.w[i] = glm::vec3(coneDirection(D3(0, 1, 0), 3.14159265358979323846, r(13), r(14)) * (spin * r(15)));
                });
                w.set(detail::kNextId, double(nextId + int64_t(spawns.size())));
                c.out("geometry", w.result());
            },
    });
}

// ---------------------------------------------------------------- Age and Kill

void ageKillNode()
{
    registerDecl({
        .type = "ParticleAgeKill",
        .label = "Age and Kill Particles",
        .category = kCategory,
        .doc = "Ages particles by the step and removes those past their lifetime, those below a ground plane, those inside a kill "
               "mesh, and those where Kill is true. Removed particles are kept for one step as death events, which Spawn on Event "
               "reads.",
        .sockets = {.inputs = {geoIn(), geoIn("killMesh", "A closed mesh: particles inside it are removed."),
                               fin("kill", T::Bool, false, Implicit::None, "Particles to remove (an attribute test, for example)."),
                               in("useGround", T::Bool, false, "Remove particles below the ground plane."),
                               in("groundPoint", T::Vector, vec(0, 0, 0)), in("groundNormal", T::Vector, vec(0, 1, 0)),
                               in("ageByStep", T::Bool, true, "Advance age by the step. Off for a second Age and Kill in the same step.")},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                clearDeaths(w);
                Cloud cl(w.mesh);
                const double dt = c.b("ageByStep") ? stepOf(c) : 0.0;
                std::vector<uint8_t> kill = expand<uint8_t>(evaluate(c.field("kill"), FieldContext::forPoints(w.mesh), T::Bool), cl.size());
                std::shared_ptr<const Collider> killMesh = colliderOf(c.geometry("killMesh"));
                const bool ground = c.b("useGround");
                const D3 gp = c.v("groundPoint"), gn = glm::length(c.v("groundNormal")) > 0 ? glm::normalize(c.v("groundNormal")) : D3(0, 1, 0);
                std::vector<uint8_t> keep(cl.size(), 1);
                parallel(cl.size(), [&](size_t k) {
                    cl.age[k] += float(dt);
                    bool dead = cl.age[k] > cl.lifetime[k] || kill[k];
                    if (!dead && ground && glm::dot(cl.P[k] - gp, gn) < 0.0)
                        dead = true;
                    if (!dead && killMesh && inside(*killMesh, cl.P[k]))
                        dead = true;
                    keep[k] = !dead;
                });
                if (std::find(keep.begin(), keep.end(), uint8_t(0)) != keep.end())
                {
                    recordDeaths(w, cl, keep);
                    w.mesh = keepPoints(w.mesh, keep);
                }
                c.out("geometry", w.result());
            },
    });
}

// ---------------------------------------------------------------- Forces

/** A force node: adds force(position, velocity, mass, index) to the particles' force attribute where selected. */
void forceNode(std::string type, std::string label, std::string doc, std::vector<SocketDecl> inputs,
               std::function<std::function<D3(size_t k, const Cloud& cl)>(ExecContext& c, const geo::Mesh& m)> make)
{
    std::vector<SocketDecl> all = {geoIn(), selectionIn()};
    all.insert(all.end(), inputs.begin(), inputs.end());
    registerDecl({
        .type = std::move(type),
        .label = std::move(label),
        .category = kCategory,
        .doc = std::move(doc) + " Forces add up in the force attribute, which Particle Solver turns into motion.",
        .sockets = {.inputs = std::move(all), .outputs = {geoOut()}},
        .exec =
            [make](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                Cloud cl(w.mesh);
                if (cl.size())
                {
                    std::vector<uint8_t> sel = selectionOf(c, w.mesh);
                    auto f = make(c, w.mesh);
                    parallel(cl.size(), [&](size_t k) {
                        if (sel[k])
                            cl.force[k] += glm::vec3(f(k, cl));
                    });
                }
                c.out("geometry", w.result());
            },
    });
}

void forceNodes()
{
    forceNode("ParticleGravity", "Gravity Force", "Pulls particles with a constant acceleration, whatever their mass.",
              {fin("gravity", T::Vector, vec(0, -980, 0), Implicit::None, "Acceleration in units per second squared (cm: -980 is Earth's).")},
              [](ExecContext& c, const geo::Mesh& m) {
                  std::vector<D3> g = vectorsOf(c, "gravity", m);
                  return [g = std::move(g)](size_t k, const Cloud& cl) { return g[k] * double(cl.mass[k]); };
              });
    forceNode("ParticleWind", "Wind Force", "Pushes particles toward the wind's velocity, harder the more they differ from it.",
              {fin("wind", T::Vector, vec(100, 0, 0), Implicit::None, "Wind velocity, units per second."),
               fin("strength", T::Float, 1.0, Implicit::None, "How quickly particles take on the wind's speed, per second.")},
              [](ExecContext& c, const geo::Mesh& m) {
                  std::vector<D3> wind = vectorsOf(c, "wind", m);
                  std::vector<double> s = floatsOf(c, "strength", m);
                  return [wind = std::move(wind), s = std::move(s)](size_t k, const Cloud& cl) {
                      return (wind[k] - D3(cl.v[k])) * s[k] * double(cl.mass[k]);
                  };
              });
    forceNode("ParticleDrag", "Drag Force", "Slows particles in proportion to their speed (air resistance).",
              {fin("drag", T::Float, 0.5, Implicit::None, "Share of the velocity lost per second.")},
              [](ExecContext& c, const geo::Mesh& m) {
                  std::vector<double> d = floatsOf(c, "drag", m);
                  return [d = std::move(d)](size_t k, const Cloud& cl) { return -D3(cl.v[k]) * d[k] * double(cl.mass[k]); };
              });
    forceNode("ParticleTurbulence", "Turbulence Force", "Swirls particles with animated curl noise, which never bunches them up.",
              {fin("strength", T::Float, 200.0, Implicit::None, "Acceleration at full noise."),
               bounded(in("scale", T::Float, 20.0, "Size of the swirls in scene units."), 1e-6),
               in("speed", T::Float, 1.0, "How fast the noise changes, per second."), in("seed", T::Int, 0)},
              [](ExecContext& c, const geo::Mesh& m) {
                  std::vector<double> s = floatsOf(c, "strength", m);
                  const double scale = c.f("scale"), t = c.env.time * c.f("speed");
                  const uint32_t seed = uint32_t(c.i("seed"));
                  return [s = std::move(s), scale, t, seed](size_t k, const Cloud& cl) {
                      return curlNoise(cl.P[k] / scale, t, seed) * s[k] * double(cl.mass[k]);
                  };
              });
    forceNode("ParticleVortex", "Vortex Force", "Spins particles around an axis, pulling them in or pushing them out as well.",
              {in("center", T::Vector, vec(0, 0, 0)), in("axis", T::Vector, vec(0, 1, 0)),
               fin("strength", T::Float, 500.0, Implicit::None, "Tangential acceleration."),
               fin("pull", T::Float, 0.0, Implicit::None, "Acceleration toward the axis (negative pushes out)."),
               bounded(in("falloff", T::Float, 0.0, "Distance past which the vortex fades (0: none)."), 0.0)},
              [](ExecContext& c, const geo::Mesh& m) {
                  std::vector<double> s = floatsOf(c, "strength", m), pull = floatsOf(c, "pull", m);
                  const D3 center = c.v("center"), axis = glm::length(c.v("axis")) > 0 ? glm::normalize(c.v("axis")) : D3(0, 1, 0);
                  const double falloff = c.f("falloff");
                  return [s = std::move(s), pull = std::move(pull), center, axis, falloff](size_t k, const Cloud& cl) {
                      D3 r = cl.P[k] - center;
                      r -= axis * glm::dot(r, axis);
                      const double d = glm::length(r);
                      if (d < 1e-9)
                          return D3(0.0);
                      const double fade = falloff > 0.0 ? std::max(0.0, 1.0 - d / falloff) : 1.0;
                      return (glm::cross(axis, r / d) * s[k] - (r / d) * pull[k]) * fade * double(cl.mass[k]);
                  };
              });
    forceNode("ParticleAttract", "Attract Force", "Pulls particles toward the nearest point of a target (points, a mesh's points or curves), "
              "or pushes them away with a negative strength.",
              {geoIn("target", "Points, mesh points or curves to pull toward."),
               fin("strength", T::Float, 300.0, Implicit::None, "Acceleration toward the target; negative repels."),
               bounded(in("radius", T::Float, 0.0, "Distance past which the target has no effect (0: everywhere)."), 0.0)},
              [](ExecContext& c, const geo::Mesh& m) {
                  GeometryPtr tg = c.geometry("target");
                  auto pts = std::make_shared<std::vector<D3>>();
                  if (tg->points)
                      pts->insert(pts->end(), tg->points->positions().begin(), tg->points->positions().end());
                  if (tg->mesh)
                      for (geo::Index p = 0; p < tg->mesh->pointCapacity(); ++p)
                          if (tg->mesh->pointValid(p))
                              pts->push_back(tg->mesh->position(p));
                  if (tg->curves)
                  {
                      CurveSet ev = tg->curves->evaluated();
                      pts->insert(pts->end(), ev.positions.begin(), ev.positions.end());
                  }
                  std::vector<double> s = floatsOf(c, "strength", m);
                  const double radius = c.f("radius");
                  return [pts, s = std::move(s), radius](size_t k, const Cloud& cl) {
                      double best = std::numeric_limits<double>::max();
                      D3 to(0.0);
                      for (const D3& q : *pts)
                      {
                          const double d = glm::length(q - cl.P[k]);
                          if (d < best)
                          {
                              best = d;
                              to = q - cl.P[k];
                          }
                      }
                      if (best < 1e-9 || best == std::numeric_limits<double>::max() || (radius > 0.0 && best > radius))
                          return D3(0.0);
                      return to / best * s[k] * double(cl.mass[k]);
                  };
              });
    forceNode("ParticleVolumeForce", "Volume Force", "Pushes particles along a vector volume such as a Plume velocity grid: as wind "
              "(particles take on the volume's velocity) or as acceleration.",
              {geoIn("volume", "A geometry holding a vector volume."),
               fin("strength", T::Float, 1.0, Implicit::None, "Wind: how quickly particles match the volume, per second. Acceleration: scale."),
               in("asWind", T::Bool, true, "Treat the vectors as a velocity to match rather than an acceleration.")},
              [](ExecContext& c, const geo::Mesh& m) {
                  GeometryPtr vg = c.geometry("volume");
                  std::shared_ptr<const Volume> vol = vg->volume && vg->volume->isVector() ? vg->volume : nullptr;
                  std::vector<double> s = floatsOf(c, "strength", m);
                  const bool wind = c.b("asWind");
                  return [vol, s = std::move(s), wind](size_t k, const Cloud& cl) {
                      if (!vol)
                          return D3(0.0);
                      const D3 f = vol->sampleVector(cl.P[k]);
                      return (wind ? (f - D3(cl.v[k])) : f) * s[k] * double(cl.mass[k]);
                  };
              });
}

// ---------------------------------------------------------------- Solver

void solverNode()
{
    registerDecl({
        .type = "ParticleSolver",
        .label = "Particle Solver",
        .category = kCategory,
        .doc = "Moves particles by their forces over the step (semi-implicit Euler: velocity first, then position), turns them by "
               "their angular velocity, and clears the forces for the next step. Stuck particles are left to Stick and Slide.",
        .sockets = {.inputs = {geoIn(), bounded(in("maxSpeed", T::Float, 0.0, "Speed limit, units per second (0: none)."), 0.0),
                               in("spin", T::Bool, true, "Turn orient by the angular velocity w.")},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                Cloud cl(w.mesh);
                const double dt = stepOf(c), maxSpeed = c.f("maxSpeed");
                const bool spin = c.b("spin");
                w.mesh.pointAttrs().add(attr::kPrev, geo::AttrType::Float3);
                w.mesh.pointAttrs().add(attr::kFresh, geo::AttrType::Bool);
                std::span<glm::vec3> prev = w.mesh.pointAttrs().get<glm::vec3>(attr::kPrev);
                std::span<bool> fresh = w.mesh.pointAttrs().get<bool>(attr::kFresh);
                cl.rebind();
                parallel(cl.size(), [&](size_t k) {
                    if (fresh[k])
                        fresh[k] = false;
                    else
                        prev[k] = glm::vec3(cl.P[k]);
                    if (cl.state[k] == int32_t(State::Stuck))
                    {
                        cl.force[k] = glm::vec3(0.0f);
                        return;
                    }
                    D3 v = D3(cl.v[k]) + D3(cl.force[k]) / std::max(1e-9, double(cl.mass[k])) * dt;
                    const double speed = glm::length(v);
                    if (maxSpeed > 0.0 && speed > maxSpeed)
                        v *= maxSpeed / speed;
                    cl.v[k] = glm::vec3(v);
                    cl.P[k] += v * dt;
                    if (spin)
                        cl.orient[k] = integrateOrient(cl.orient[k], cl.w[k], dt);
                    cl.force[k] = glm::vec3(0.0f);
                });
                c.out("geometry", w.result());
            },
    });
}

// ---------------------------------------------------------------- Collide

void collideNode()
{
    registerDecl({
        .type = "ParticleCollide",
        .label = "Collide Particles",
        .category = kCategory,
        .doc = "Bounces particles off a mesh, which may move, deform or be skinned. Each particle's path over the step is traced "
               "against the mesh as it is now, starting from where the surface carried it, so fast particles never pass through. "
               "A share of hits stick, and Stick and Slide moves those on. Hits are written as the attributes hit, hitP, hitN, "
               "hitTime and hitCount.",
        .sockets = {.inputs = {geoIn(), geoIn("collider", "The mesh to collide with, usually from Object Info."), selectionIn(),
                               bounded(in("bounce", T::Float, 0.3, "Share of the speed into the surface kept after the hit."), 0.0, 1.0),
                               bounded(in("friction", T::Float, 0.2, "Share of the speed along the surface lost in a hit."), 0.0, 1.0),
                               bounded(in("stick", T::Float, 0.0, "Chance a hit sticks the particle to the surface."), 0.0, 1.0),
                               bounded(in("thickness", T::Float, 0.05, "Distance particles are kept off the surface."), 0.0),
                               in("seed", T::Int, 0)},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                std::shared_ptr<const Collider> col = colliderOf(c.geometry("collider"));
                const std::string prevKey = "collide." + c.node.name + ".prev";
                Cloud cl(w.mesh);
                geo::AttributeSet& a = w.mesh.pointAttrs();
                a.add(attr::kHit, geo::AttrType::Bool);
                a.add(attr::kHitPos, geo::AttrType::Float3);
                a.add(attr::kHitNormal, geo::AttrType::Float3);
                a.add(attr::kHitTime, geo::AttrType::Float);
                a.add(attr::kHitCount, geo::AttrType::Int);
                a.add(attr::kStickTri, geo::AttrType::Int);
                a.add(attr::kStickBary, geo::AttrType::Float3);
                a.add(attr::kSlideV, geo::AttrType::Float3);
                cl.rebind();
                std::span<bool> hit = a.get<bool>(attr::kHit);
                std::span<glm::vec3> hitP = a.get<glm::vec3>(attr::kHitPos), hitN = a.get<glm::vec3>(attr::kHitNormal);
                std::span<float> hitT = a.get<float>(attr::kHitTime);
                std::span<int32_t> hitCount = a.get<int32_t>(attr::kHitCount), stickTri = a.get<int32_t>(attr::kStickTri);
                std::span<glm::vec3> stickBary = a.get<glm::vec3>(attr::kStickBary), slideV = a.get<glm::vec3>(attr::kSlideV);
                std::span<const glm::vec3> prevP = a.get<glm::vec3>(attr::kPrev);
                std::fill(hit.begin(), hit.end(), false);
                if (col && cl.size())
                {
                    const std::vector<double> prev = w.detail[prevKey];
                    const bool moving = prev.size() == size_t(col->mesh->numPoints()) * 3;
                    std::vector<uint8_t> sel = selectionOf(c, w.mesh);
                    const double dt = stepOf(c), bounce = c.f("bounce"), friction = c.f("friction"), stick = c.f("stick");
                    const double thick = c.f("thickness"), now = c.env.time;
                    const uint32_t seed = uint32_t(c.i("seed"));
                    parallel(cl.size(), [&](size_t k) {
                        if (!sel[k] || cl.state[k] != int32_t(State::Free))
                            return;
                        const D3 p1 = cl.P[k];
                        D3 p0 = k < prevP.size() ? D3(prevP[k]) : p1 - D3(cl.v[k]) * dt;
                        if (moving)
                        {
                            // Carry the start along with the surface closest it, so a face sweeping into a particle hits it.
                            geo::BvhClosest closest;
                            const double reach = glm::length(p1 - p0) + thick * 4.0 + 1e-6;
                            if (col->bvh.closestPoint(p0, closest, reach * 4.0))
                                p0 += col->at(closest.triangle, closest.bary) - col->previous(closest.triangle, closest.bary, prev);
                        }
                        const D3 seg = p1 - p0;
                        const double len = glm::length(seg);
                        if (len < 1e-12)
                            return;
                        const D3 dir = seg / len;
                        geo::BvhHit h;
                        if (!col->bvh.raycast(p0, dir, h, len + thick))
                            return;
                        D3 n = col->normal(h.triangle);
                        if (glm::dot(n, dir) > 0.0)
                            n = -n;
                        const D3 vc = moving ? (col->at(h.triangle, h.bary) - col->previous(h.triangle, h.bary, prev)) / dt : D3(0.0);
                        D3 vr = D3(cl.v[k]) - vc;
                        const double vn = glm::dot(vr, n);
                        const D3 vt = vr - n * vn;
                        vr = vt * (1.0 - friction) - n * (std::min(vn, 0.0) * bounce) + n * std::max(vn, 0.0);
                        cl.P[k] = h.point + n * thick;
                        cl.v[k] = glm::vec3(vr + vc);
                        hit[k] = true;
                        hitP[k] = glm::vec3(h.point);
                        hitN[k] = glm::vec3(n);
                        hitT[k] = float(now);
                        ++hitCount[k];
                        if (stick > 0.0 && random01(uint32_t(cl.id[k]), seed, 0x5717u + uint32_t(hitCount[k])) < stick)
                        {
                            cl.state[k] = int32_t(State::Stuck);
                            stickTri[k] = int32_t(h.triangle);
                            stickBary[k] = glm::vec3(h.bary);
                            slideV[k] = glm::vec3(vt * (1.0 - friction));
                            cl.v[k] = glm::vec3(vc);
                        }
                    });
                }
                if (col)
                    w.detail[prevKey] = flatPositions(*col->mesh);
                c.out("geometry", w.result());
            },
    });
}

// ---------------------------------------------------------------- Stick and Slide

void stickSlideNode()
{
    registerDecl({
        .type = "ParticleStickSlide",
        .label = "Stick and Slide",
        .category = kCategory,
        .doc = "Keeps stuck particles on the surface they hit, by triangle and position within it, so they ride a deforming or "
               "skinned mesh. They slide downhill under gravity, slowed by friction, and fall off where the surface turns past "
               "Detach Angle from upright (a drop leaving a chin). Where they pass, the surface gets wetter, and Particle Wetness "
               "writes that onto the mesh. The collider must be the one Collide used.",
        .sockets = {.inputs = {geoIn(), geoIn("collider", "The same mesh Collide used."),
                               in("gravity", T::Vector, vec(0, -980, 0), "Pull along the surface."),
                               bounded(in("slide", T::Float, 0.3, "Share of gravity that drags stuck particles along the surface."), 0.0),
                               bounded(in("friction", T::Float, 3.0, "Share of the sliding speed lost per second."), 0.0),
                               bounded(in("detachAngle", T::Float, 110.0,
                                          "Particles fall where the surface normal is this many degrees or more from straight up."),
                                       0.0, 180.0),
                               bounded(in("thickness", T::Float, 0.05, "Distance kept off the surface."), 0.0),
                               bounded(in("wetDecay", T::Float, 0.2, "Share of the wetness lost per second."), 0.0)},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                std::shared_ptr<const Collider> col = colliderOf(c.geometry("collider"));
                const std::string prevKey = "stick." + c.node.name + ".prev";
                Cloud cl(w.mesh);
                geo::AttributeSet& a = w.mesh.pointAttrs();
                a.add(attr::kStickTri, geo::AttrType::Int);
                a.add(attr::kStickBary, geo::AttrType::Float3);
                a.add(attr::kSlideV, geo::AttrType::Float3);
                std::span<int32_t> stickTri = a.get<int32_t>(attr::kStickTri);
                std::span<glm::vec3> stickBary = a.get<glm::vec3>(attr::kStickBary), slideV = a.get<glm::vec3>(attr::kSlideV);
                cl.rebind();
                if (!col)
                {
                    c.out("geometry", w.result());
                    return;
                }
                const std::vector<double> prev = w.detail[prevKey];
                const double dt = stepOf(c), slide = c.f("slide"), friction = c.f("friction"), thick = c.f("thickness");
                const D3 g = c.v("gravity");
                const D3 up = glm::length(g) > 0 ? -glm::normalize(g) : D3(0, 1, 0);
                const double cosDetach = std::cos(c.f("detachAngle") * kDegToRad);
                const geo::Index tris = col->bvh.triangleCount();
                const size_t points = size_t(col->mesh->pointCapacity());
                std::vector<double>& wet = w.detail[kWetKey];
                if (wet.size() != points)
                    wet.assign(points, 0.0);
                const double decay = std::exp(-c.f("wetDecay") * dt);
                for (double& x : wet)
                    x *= decay;
                std::vector<std::array<std::pair<geo::Index, double>, 3>> deposits(cl.size());
                parallel(cl.size(), [&](size_t k) {
                    for (auto& d : deposits[k])
                        d = {0, 0.0};
                    if (cl.state[k] != int32_t(State::Stuck))
                        return;
                    const geo::Index tri = geo::Index(stickTri[k]);
                    if (tri >= tris)
                    {
                        cl.state[k] = int32_t(State::Free);
                        return;
                    }
                    const D3 b = D3(stickBary[k]);
                    const D3 pos = col->at(tri, b), n = col->normal(tri);
                    const D3 vc = (pos - col->previous(tri, b, prev)) / dt;
                    D3 vt = D3(slideV[k]) + (g - n * glm::dot(g, n)) * slide * dt;
                    vt *= std::exp(-friction * dt);
                    vt -= n * glm::dot(vt, n);
                    geo::BvhClosest closest;
                    if (!col->bvh.closestPoint(pos + vt * dt, closest))
                        return;
                    const D3 n2 = col->normal(closest.triangle);
                    const D3 outN = glm::dot(n2, n) < 0.0 ? -n2 : n2;
                    cl.P[k] = closest.point + outN * thick;
                    cl.v[k] = glm::vec3(vt + vc);
                    if (glm::dot(outN, up) < cosDetach)
                    {
                        cl.state[k] = int32_t(State::Free);
                        return;
                    }
                    stickTri[k] = int32_t(closest.triangle);
                    stickBary[k] = glm::vec3(closest.bary);
                    slideV[k] = glm::vec3(vt - outN * glm::dot(vt, outN));
                    const geo::Index* tp = &col->triPoints[size_t(closest.triangle) * 3];
                    for (int i = 0; i < 3; ++i)
                        deposits[k][size_t(i)] = {tp[i], closest.bary[i] * dt};
                });
                for (const auto& d : deposits)
                    for (const auto& [p, amount] : d)
                        if (amount > 0.0 && size_t(p) < wet.size())
                            wet[size_t(p)] = std::min(1.0, wet[size_t(p)] + amount * 10.0);
                w.detail[prevKey] = flatPositions(*col->mesh);
                c.out("geometry", w.result());
            },
    });
}

void wetnessNode()
{
    registerDecl({
        .type = "ParticleWetness",
        .label = "Particle Wetness",
        .category = kCategory,
        .doc = "Writes the wetness Stick and Slide left on a surface onto that mesh as a 0 to 1 point attribute: a wet streak for "
               "a material, a mask or Texture States. Particles is the simulation's output, and the mesh must be its collider.",
        .sockets = {.inputs = {geoIn("geometry", "The collider mesh."), geoIn("particles", "The particle simulation's output."),
                               in("name", T::String, "wet", "Attribute to write.")},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                GeometryPtr g = c.geometry("geometry"), parts = c.geometry("particles");
                const std::vector<double>& wet = parts->detailValue(kWetKey);
                if (!g->mesh)
                {
                    c.out("geometry", g);
                    return;
                }
                geo::Mesh m = *g->mesh;
                std::span<float> out = m.pointAttrs().getOrAdd<float>(c.s("name"));
                for (size_t p = 0; p < out.size(); ++p)
                    out[p] = p < wet.size() ? float(wet[p]) : 0.0f;
                Geometry r = *g;
                r.mesh = std::make_shared<const geo::Mesh>(std::move(m));
                c.out("geometry", makeGeometry(std::move(r)));
            },
    });
}

// ---------------------------------------------------------------- Separate

void separateNode()
{
    registerDecl({
        .type = "ParticleSeparate",
        .label = "Separate Particles",
        .category = kCategory,
        .doc = "Pushes overlapping particles apart by their radii in a few position-based passes, can pull closest ones together, "
               "and can merge deep overlaps into one bigger drop that keeps the volume and momentum of both. It isn't a fluid "
               "solver: drops clump and merge, they don't flow.",
        .sockets = {.inputs = {geoIn(), bounded(in("iterations", T::Int, 2), 1, 32),
                               bounded(in("stiffness", T::Float, 1.0, "Share of each overlap removed per pass."), 0.0, 1.0),
                               bounded(in("cohesion", T::Float, 0.0, "Pull between particles that are just apart."), 0.0, 1.0),
                               bounded(in("cohesionRange", T::Float, 1.5, "Cohesion reaches this many times the touching distance."), 1.0),
                               in("merge", T::Bool, false, "Merge particles overlapping by more than Merge Overlap into one."),
                               bounded(in("mergeOverlap", T::Float, 0.5, "Overlap, as a share of the smaller radius, that merges."), 0.0, 1.0)},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                Cloud cl(w.mesh);
                const size_t n = cl.size();
                if (n < 2)
                {
                    c.out("geometry", w.result());
                    return;
                }
                const double dt = stepOf(c), stiff = c.f("stiffness"), cohesion = c.f("cohesion"), range = c.f("cohesionRange");
                float maxR = 0.0f;
                for (float r : cl.pscale)
                    maxR = std::max(maxR, r);
                const double cell = std::max(1e-6, 2.0 * double(maxR) * (cohesion > 0.0 ? range : 1.0));
                auto cellOf = [&](const D3& p) { return glm::i64vec3(glm::floor(p / cell)); };
                auto keyOf = [](const glm::i64vec3& q) {
                    return uint64_t(q.x) * 73856093ull ^ uint64_t(q.y) * 19349663ull ^ uint64_t(q.z) * 83492791ull;
                };
                std::vector<std::pair<uint64_t, uint32_t>> order(n);
                std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> cells;
                auto rebuild = [&] {
                    for (size_t k = 0; k < n; ++k)
                        order[k] = {keyOf(cellOf(cl.P[k])), uint32_t(k)};
                    std::sort(order.begin(), order.end());
                    cells.clear();
                    for (uint32_t s = 0; s < n;)
                    {
                        uint32_t e = s;
                        while (e < n && order[e].first == order[s].first)
                            ++e;
                        cells[order[s].first] = {s, e};
                        s = e;
                    }
                };
                auto neighbours = [&](size_t k, auto&& fn) {
                    const glm::i64vec3 q = cellOf(cl.P[k]);
                    for (int dz = -1; dz <= 1; ++dz)
                        for (int dy = -1; dy <= 1; ++dy)
                            for (int dx = -1; dx <= 1; ++dx)
                                if (auto it = cells.find(keyOf(q + glm::i64vec3(dx, dy, dz))); it != cells.end())
                                    for (uint32_t s = it->second.first; s < it->second.second; ++s)
                                        if (order[s].second != k)
                                            fn(size_t(order[s].second));
                };
                std::vector<D3> corr(n);
                for (int64_t it = 0; it < c.i("iterations"); ++it)
                {
                    rebuild();
                    parallel(n, [&](size_t k) {
                        D3 sum(0.0);
                        neighbours(k, [&](size_t j) {
                            const D3 d = cl.P[k] - cl.P[j];
                            const double dist = glm::length(d), touch = double(cl.pscale[k] + cl.pscale[j]);
                            if (dist < 1e-12)
                                return;
                            if (dist < touch)
                                sum += d / dist * ((touch - dist) * 0.5 * stiff);
                            else if (cohesion > 0.0 && dist < touch * range)
                                sum -= d / dist * ((dist - touch) * 0.5 * cohesion);
                        });
                        corr[k] = cl.state[k] == int32_t(State::Stuck) ? D3(0.0) : sum;
                    });
                    parallel(n, [&](size_t k) {
                        cl.P[k] += corr[k];
                        cl.v[k] += glm::vec3(corr[k] / dt * 0.5);
                    });
                }
                if (c.b("merge"))
                {
                    rebuild();
                    const double overlap = c.f("mergeOverlap");
                    std::vector<uint8_t> keep(n, 1);
                    for (size_t k = 0; k < n; ++k)
                    {
                        if (!keep[k])
                            continue;
                        neighbours(k, [&](size_t j) {
                            if (!keep[j] || !keep[k] || j < k)
                                return;
                            const double dist = glm::length(cl.P[k] - cl.P[j]);
                            const double rk = cl.pscale[k], rj = cl.pscale[j];
                            if (rk + rj - dist < overlap * std::min(rk, rj))
                                return;
                            const double mk = cl.mass[k], mj = cl.mass[j], m = mk + mj;
                            cl.P[k] = (cl.P[k] * mk + cl.P[j] * mj) / m;
                            cl.v[k] = glm::vec3((D3(cl.v[k]) * mk + D3(cl.v[j]) * mj) / m);
                            cl.mass[k] = float(m);
                            cl.pscale[k] = float(std::cbrt(rk * rk * rk + rj * rj * rj));
                            keep[j] = 0;
                        });
                    }
                    if (std::find(keep.begin(), keep.end(), uint8_t(0)) != keep.end())
                        w.mesh = keepPoints(w.mesh, keep);
                }
                c.out("geometry", w.result());
            },
    });
}

// ---------------------------------------------------------------- Spawn on Event

void spawnOnEventNode()
{
    registerDecl({
        .type = "ParticleSpawnOnEvent",
        .label = "Spawn on Event",
        .category = kCategory,
        .doc = "Adds particles where an event happened this step: a collision (splashes, sparks off a hit), a death (bursts at the "
               "end of a life) or a particle reaching an age. Children start at the event, fan out in a cone and take on the "
               "parent's colour and part of its size and velocity. Place it after the node that makes the event.",
        .props = {prop("event", {"collision", "death", "age"}, "collision",
                       "collision: particles Collide hit this step. death: particles Age and Kill removed this step. age: particles "
                       "passing Age this step.")},
        .sockets = {.inputs = {geoIn(), bounded(in("count", T::Int, 5, "Children per event."), 0, 10000),
                               bounded(in("countRandom", T::Float, 0.0, "Share of Count dropped at random."), 0.0, 1.0),
                               in("speed", T::Float, 50.0), bounded(in("spread", T::Float, 60.0, "Cone half-angle, degrees."), 0.0, 180.0),
                               in("inherit", T::Float, 0.2, "Share of the parent's velocity added."),
                               bounded(in("sizeScale", T::Float, 0.4, "Child radius as a share of the parent's."), 0.0),
                               bounded(in("lifetime", T::Float, 0.6), 0.0), bounded(in("lifetimeRandom", T::Float, 0.3), 0.0, 1.0),
                               bounded(in("age", T::Float, 1.0, "Age event: seconds."), 0.0),
                               bounded(in("generations", T::Int, 1,
                                          "How many generations spawn: 1 lets only emitted particles spawn, 2 their children as well."),
                                       1, 8),
                               in("seed", T::Int, 0)},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                Cloud cl(w.mesh);
                const std::string event = c.prop("event");
                const double dt = stepOf(c);
                struct Parent
                {
                    D3 p, v, axis;
                    glm::vec3 color;
                    float scale;
                    int32_t id;
                    int32_t generation = 0;
                };
                std::span<const int32_t> generation = w.mesh.pointAttrs().get<int32_t>(attr::kGeneration);
                auto genOf = [&](size_t k) { return k < generation.size() ? generation[k] : 0; };
                std::vector<Parent> parents;
                if (event == "death")
                {
                    const std::vector<double>& pos = w.detail[detail::kDeathPos];
                    const std::vector<double>& vel = w.detail[detail::kDeathVel];
                    const std::vector<double>& ids = w.detail[detail::kDeathId];
                    const std::vector<double>& col = w.detail[detail::kDeathColor];
                    const std::vector<double>& scl = w.detail[detail::kDeathScale];
                    const std::vector<double>& gens = w.detail[detail::kDeathGeneration];
                    for (size_t k = 0; k < ids.size() && k * 3 + 2 < pos.size() && k * 3 + 2 < vel.size(); ++k)
                    {
                        const D3 v(vel[k * 3], vel[k * 3 + 1], vel[k * 3 + 2]);
                        parents.push_back({D3(pos[k * 3], pos[k * 3 + 1], pos[k * 3 + 2]), v, glm::length(v) > 0 ? glm::normalize(v) : D3(0, 1, 0),
                                           k * 3 + 2 < col.size() ? glm::vec3(col[k * 3], col[k * 3 + 1], col[k * 3 + 2]) : glm::vec3(1.0f),
                                           k < scl.size() ? float(scl[k]) : 1.0f, int32_t(ids[k]), k < gens.size() ? int32_t(gens[k]) : 0});
                    }
                }
                else if (event == "collision")
                {
                    std::span<const bool> hit = w.mesh.pointAttrs().get<bool>(attr::kHit);
                    std::span<const glm::vec3> hitP = w.mesh.pointAttrs().get<glm::vec3>(attr::kHitPos);
                    std::span<const glm::vec3> hitN = w.mesh.pointAttrs().get<glm::vec3>(attr::kHitNormal);
                    for (size_t k = 0; k < hit.size() && k < hitP.size() && k < hitN.size(); ++k)
                        if (hit[k])
                            parents.push_back({D3(hitP[k]) + D3(hitN[k]) * 1e-3, D3(cl.v[k]), D3(hitN[k]), cl.Cd[k], cl.pscale[k], cl.id[k], genOf(k)});
                }
                else
                {
                    const float age = float(c.f("age"));
                    for (size_t k = 0; k < cl.size(); ++k)
                        if (cl.age[k] >= age && cl.age[k] - float(dt) < age)
                            parents.push_back({cl.P[k], D3(cl.v[k]), glm::length(cl.v[k]) > 0 ? glm::normalize(D3(cl.v[k])) : D3(0, 1, 0),
                                               cl.Cd[k], cl.pscale[k], cl.id[k], genOf(k)});
                }
                // Children of children only up to the limit, so splashes of splashes can't multiply without end.
                const int64_t maxGeneration = c.i("generations");
                std::erase_if(parents, [&](const Parent& p) { return p.generation >= maxGeneration; });
                const uint32_t seed = uint32_t(c.i("seed"));
                const int64_t count = c.i("count");
                const double countRandom = c.f("countRandom");
                std::vector<int64_t> made(parents.size());
                int64_t total = 0;
                for (size_t p = 0; p < parents.size(); ++p)
                {
                    made[p] = int64_t(std::llround(double(count) * (1.0 - countRandom * random01(uint32_t(parents[p].id), seed, 0xE1u))));
                    total += made[p];
                }
                int64_t nextId = int64_t(w.value(detail::kNextId));
                const size_t first = cl.size();
                w.mesh.reserve(first + size_t(total), 0, 0, 0);
                for (size_t p = 0; p < parents.size(); ++p)
                    for (int64_t i = 0; i < made[p]; ++i)
                        w.mesh.addPoint(parents[p].p);
                cl.rebind();
                std::span<int32_t> childGen = w.mesh.pointAttrs().getOrAdd<int32_t>(attr::kGeneration);
                cl.rebind();
                const double speed = c.f("speed"), spread = c.f("spread") * kDegToRad, inherit = c.f("inherit"), sizeScale = c.f("sizeScale");
                const double life = c.f("lifetime"), lifeRand = c.f("lifetimeRandom");
                size_t at = first;
                for (size_t p = 0; p < parents.size(); ++p)
                {
                    const Parent& par = parents[p];
                    for (int64_t i = 0; i < made[p]; ++i, ++at)
                    {
                        const uint32_t pid = uint32_t(nextId++);
                        auto r = [&](uint32_t salt) { return random01(pid, seed, salt); };
                        const D3 dir = coneDirection(par.axis, spread, r(1), r(2));
                        const D3 v = dir * speed * (0.5 + 0.5 * r(3)) + par.v * inherit;
                        cl.id[at] = int32_t(pid);
                        cl.state[at] = int32_t(State::Free);
                        cl.v[at] = glm::vec3(v);
                        cl.age[at] = 0.0f;
                        cl.lifetime[at] = float(life * (1.0 - lifeRand * r(4)));
                        cl.pscale[at] = par.scale * float(sizeScale);
                        cl.mass[at] = float(sizeScale * sizeScale * sizeScale);
                        cl.Cd[at] = par.color;
                        cl.alpha[at] = 1.0f;
                        childGen[at] = par.generation + 1;
                    }
                }
                w.set(detail::kNextId, double(nextId));
                c.out("geometry", w.result());
            },
    });
}

// ---------------------------------------------------------------- Over Life

struct Key
{
    double t;
    glm::dvec3 value;
};

/** "0:1; 0.5:0.8; 1:0", or with colours "0:1,1,1; 1:0.2,0.4,1". */
std::vector<Key> parseRamp(const std::string& text)
{
    std::vector<Key> keys;
    size_t start = 0;
    while (start <= text.size())
    {
        size_t end = text.find(';', start);
        if (end == std::string::npos)
            end = text.size();
        const std::string item = text.substr(start, end - start);
        if (size_t colon = item.find(':'); colon != std::string::npos)
        {
            try
            {
                Key k{};
                k.t = std::stod(item.substr(0, colon));
                const std::string rest = item.substr(colon + 1);
                double v[3] = {0, 0, 0};
                int got = 0;
                for (size_t s = 0; got < 3 && s < rest.size();)
                {
                    size_t e = rest.find(',', s);
                    if (e == std::string::npos)
                        e = rest.size();
                    v[got++] = std::stod(rest.substr(s, e - s));
                    s = e + 1;
                }
                k.value = got == 1 ? glm::dvec3(v[0]) : glm::dvec3(v[0], v[1], v[2]);
                keys.push_back(k);
            }
            catch (const std::exception&)
            {
            }
        }
        start = end + 1;
    }
    std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) { return a.t < b.t; });
    return keys;
}

glm::dvec3 sampleRamp(const std::vector<Key>& keys, double t)
{
    if (keys.empty())
        return glm::dvec3(1.0);
    if (t <= keys.front().t)
        return keys.front().value;
    for (size_t k = 1; k < keys.size(); ++k)
        if (t <= keys[k].t)
        {
            const double span = keys[k].t - keys[k - 1].t;
            return glm::mix(keys[k - 1].value, keys[k].value, span > 0.0 ? (t - keys[k - 1].t) / span : 1.0);
        }
    return keys.back().value;
}

/** The attribute and, for multiply, the born value it scales (NaN until first seen). */
template <class V> void driveOverLife(geo::AttributeSet& a, const std::string& name, bool multiply, const std::vector<uint8_t>& sel,
                                      const std::vector<Key>& keys, const Cloud& cl)
{
    const geo::AttrType type = geo::AttrTypeOf<V>::value;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    std::span<V> base;
    if (multiply)
    {
        const std::string baseName = "__base_" + name;
        const bool had = a.find(baseName) && a.find(baseName)->type() == type;
        geo::Attribute& b = a.add(baseName, type);
        b.setDefault(V(nan));
        if (!had)
            for (V& x : b.values<V>())
                x = V(nan);
    }
    a.add(name, type);
    std::span<V> v = a.get<V>(name);
    if (multiply)
        base = a.get<V>("__base_" + name);
    parallel(v.size(), [&](size_t k) {
        if (!sel[k])
            return;
        const double life = cl.lifetime[k] > 0.0f ? double(cl.age[k] / cl.lifetime[k]) : 1.0;
        const glm::dvec3 r = sampleRamp(keys, life);
        V target;
        if constexpr (std::is_same_v<V, float>)
            target = float(r.x);
        else
            target = glm::vec3(r);
        if (multiply)
        {
            bool unset;
            if constexpr (std::is_same_v<V, float>)
                unset = std::isnan(base[k]);
            else
                unset = std::isnan(base[k].x);
            if (unset)
                base[k] = v[k];
            v[k] = base[k] * target;
        }
        else
            v[k] = target;
    });
}

void overLifeNode()
{
    registerDecl({
        .type = "ParticleOverLife",
        .label = "Over Life",
        .category = kCategory,
        .doc = "Sets an attribute from a ramp over each particle's life (age over lifetime, 0 to 1). Use it to shrink drops, fade "
               "alpha, shift colour or raise drag. Multiply scales the value the particle was born with. Keys are "
               "\"position:value\" pairs separated by semicolons, with colours written r,g,b.",
        .props = {prop("mode", {"multiply", "set"}, "multiply", "multiply: the born value times the ramp. set: the ramp's value.")},
        .sockets = {.inputs = {geoIn(), selectionIn(),
                               in("name", T::String, "pscale", "Attribute to drive: pscale, Alpha, Cd, mass or any float or vector."),
                               in("ramp", T::String, "0:1; 1:0", "Keys over life.")},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                Cloud cl(w.mesh);
                const std::string name = c.s("name");
                const std::vector<Key> keys = parseRamp(c.s("ramp"));
                const bool multiply = c.prop("mode") == "multiply";
                geo::AttributeSet& a = w.mesh.pointAttrs();
                const std::vector<uint8_t> sel = selectionOf(c, w.mesh);
                const geo::Attribute* existing = a.find(name);
                const bool vector = existing ? existing->type() == geo::AttrType::Float3 : name == attr::kColor;
                if (!name.empty())
                {
                    if (vector)
                        driveOverLife<glm::vec3>(a, name, multiply, sel, keys, cl);
                    else
                        driveOverLife<float>(a, name, multiply, sel, keys, cl);
                }
                c.out("geometry", w.result());
            },
    });
}

// ---------------------------------------------------------------- Trails

void trailsNode()
{
    registerDecl({
        .type = "ParticleTrails",
        .label = "Particle Trails",
        .category = kCategory,
        .doc = "Draws a curve behind each particle through its last positions, for tear streams and spark streaks. Trails taper "
               "from Width at the particle to nothing at the tail. The curves replace the geometry's curves and carry radius, id "
               "and trailAge (0 at the particle, 1 at the tail).",
        .sockets = {.inputs = {geoIn(), bounded(in("length", T::Int, 8, "Positions kept per trail."), 2, 1024),
                               bounded(in("width", T::Float, 0.0, "Radius at the particle (0: its pscale)."), 0.0)},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                LILA_ZONE();

                Work w(c.geometry("geometry"));
                Cloud cl(w.mesh);
                const std::string key = "trail." + c.node.name;
                const size_t length = size_t(c.i("length"));
                std::map<int32_t, std::vector<D3>> history;
                {
                    const std::vector<double>& flat = w.detail[key];
                    for (size_t s = 0; s + 2 <= flat.size();)
                    {
                        const int32_t id = int32_t(flat[s]);
                        const size_t n = size_t(flat[s + 1]);
                        s += 2;
                        std::vector<D3>& h = history[id];
                        for (size_t i = 0; i < n && s + 3 <= flat.size(); ++i, s += 3)
                            h.push_back({flat[s], flat[s + 1], flat[s + 2]});
                    }
                }
                std::vector<double> flat;
                CurveSet curves;
                std::vector<float> radius, trailAge;
                std::vector<int32_t> ids;
                const double width = c.f("width");
                for (size_t k = 0; k < cl.size(); ++k)
                {
                    std::vector<D3> h = std::move(history[cl.id[k]]);
                    h.push_back(cl.P[k]);
                    if (h.size() > length)
                        h.erase(h.begin(), h.begin() + std::ptrdiff_t(h.size() - length));
                    flat.push_back(cl.id[k]);
                    flat.push_back(double(h.size()));
                    for (const D3& p : h)
                        flat.insert(flat.end(), {p.x, p.y, p.z});
                    if (h.size() < 2)
                        continue;
                    const std::vector<D3> pts(h.rbegin(), h.rend());
                    curves.addCurve(pts, false);
                    const double r0 = width > 0.0 ? width : double(cl.pscale[k]);
                    for (size_t i = 0; i < pts.size(); ++i)
                    {
                        const double t = double(i) / double(pts.size() - 1);
                        radius.push_back(float(r0 * (1.0 - t)));
                        trailAge.push_back(float(t));
                    }
                    ids.push_back(cl.id[k]);
                }
                w.detail[key] = std::move(flat);
                curves.syncSizes();
                std::span<float> rad = curves.pointAttrs.getOrAdd<float>("radius");
                std::copy(radius.begin(), radius.end(), rad.begin());
                std::span<float> ta = curves.pointAttrs.getOrAdd<float>("trailAge");
                std::copy(trailAge.begin(), trailAge.end(), ta.begin());
                std::span<int32_t> cid = curves.curveAttrs.getOrAdd<int32_t>("id");
                std::copy(ids.begin(), ids.end(), cid.begin());
                Geometry r = *w.result();
                r.curves = curves.numCurves() ? std::make_shared<const CurveSet>(std::move(curves)) : nullptr;
                c.out("geometry", makeGeometry(std::move(r)));
            },
    });
}

// ---------------------------------------------------------------- Display

void displayNode()
{
    registerDecl({
        .type = "ParticleDisplay",
        .label = "Particle Display",
        .category = kCategory,
        .doc = "Sets how the viewport draws the point cloud: as points of a fixed size in pixels, as spheres sized by pscale, or "
               "not at all. Points are coloured by Cd. Velocity lines draw a short tail behind each particle, Velocity Scale "
               "seconds of its motion long. For instanced meshes use Instance on Points, and for ribbons Particle Trails.",
        .props = {prop("mode", {"points", "spheres", "hidden"}, "points",
                       "points: a dot per particle, cheapest for millions. spheres: a small sphere per particle, sized by pscale. "
                       "hidden: nothing.")},
        .sockets = {.inputs = {geoIn(), bounded(in("pointSize", T::Float, 3.0, "Dot size in pixels."), 0.5, 64.0),
                               bounded(in("velocityScale", T::Float, 0.0, "Velocity line length in seconds of motion (0: none)."), 0.0)},
                    .outputs = {geoOut()}},
        .exec =
            [](ExecContext& c) {
                GeometryPtr g = c.geometry("geometry");
                auto d = std::make_shared<Detail>(g->detail ? *g->detail : Detail());
                const std::string mode = c.prop("mode");
                (*d)["display.mode"] = {mode == "spheres" ? 1.0 : mode == "hidden" ? 2.0 : 0.0};
                (*d)["display.size"] = {c.f("pointSize")};
                (*d)["display.velocity"] = {c.f("velocityScale")};
                Geometry out = *g;
                out.detail = std::move(d);
                c.out("geometry", makeGeometry(std::move(out)));
            },
    });
}
} // namespace

void registerParticleNodes()
{
    emitNode();
    ageKillNode();
    forceNodes();
    solverNode();
    collideNode();
    stickSlideNode();
    wetnessNode();
    separateNode();
    spawnOnEventNode();
    overLifeNode();
    trailsNode();
    displayNode();
}
} // namespace lila::particles
