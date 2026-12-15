#include "particles/Particles.h"

#include "gn/Field.h"
#include "gn/Texture.h"

#include <cmath>
#include <cstring>

namespace lila::particles
{
std::span<const Mapping> mappings()
{
    static const Mapping rows[] = {
        {"P", "points", "P", "Position"},
        {"id", "ids", ".pointIds", "UniqueID (row of the cache)"},
        {"v", "velocities", ".velocities", "Velocity"},
        {"pscale", "widths (diameter)", ".widths (diameter)", "SpriteSize / Scale"},
        {"orient", "orientations", "orient", "MeshOrientation"},
        {"w", "angularVelocities", "w", "-"},
        {"Cd", "primvars:displayColor", "Cd", "Color.rgb"},
        {"Alpha", "primvars:displayOpacity", "Alpha", "Color.a"},
        {"age", "primvars:age", "age", "Age"},
        {"lifetime", "primvars:lifetime", "lifetime", "Lifetime"},
        {"mass", "primvars:mass", "mass", "Mass"},
        {"state", "primvars:state", "state", "-"},
    };
    return rows;
}

void ensureLayout(geo::Mesh& m)
{
    geo::AttributeSet& a = m.pointAttrs();
    auto add = [&](std::string_view name, geo::AttrType t) -> geo::Attribute& { return a.add(name, t); };
    auto addFloat = [&](std::string_view name, float def) {
        const bool had = a.find(name) && a.find(name)->type() == geo::AttrType::Float;
        geo::Attribute& layer = add(name, geo::AttrType::Float);
        layer.setDefault(def);
        if (!had)
            for (float& x : layer.values<float>())
                x = def;
    };
    add(attr::kId, geo::AttrType::Int);
    add(attr::kState, geo::AttrType::Int);
    addFloat(attr::kAge, 0.0f);
    addFloat(attr::kLifetime, 1.0e6f);
    addFloat(attr::kMass, 1.0f);
    addFloat(attr::kScale, 1.0f);
    addFloat(attr::kAlpha, 1.0f);
    add(attr::kVelocity, geo::AttrType::Float3);
    add(attr::kAngular, geo::AttrType::Float3);
    add(attr::kForce, geo::AttrType::Float3);
    {
        const bool had = a.find(attr::kColor) && a.find(attr::kColor)->type() == geo::AttrType::Float3;
        geo::Attribute& c = add(attr::kColor, geo::AttrType::Float3);
        c.setDefault(glm::vec3(1.0f));
        if (!had)
            for (glm::vec3& x : c.values<glm::vec3>())
                x = glm::vec3(1.0f);
    }
    {
        const bool had = a.find(attr::kOrient) && a.find(attr::kOrient)->type() == geo::AttrType::Float4;
        geo::Attribute& o = add(attr::kOrient, geo::AttrType::Float4);
        o.setDefault(glm::vec4(0, 0, 0, 1));
        if (!had)
            for (glm::vec4& x : o.values<glm::vec4>())
                x = glm::vec4(0, 0, 0, 1);
    }
}

Cloud::Cloud(geo::Mesh& m) : mesh(m)
{
    if (m.hasDeleted())
        m.compact();
    ensureLayout(m);
    rebind();
}

void Cloud::rebind()
{
    geo::AttributeSet& a = mesh.pointAttrs();
    P = mesh.positions();
    id = a.get<int32_t>(attr::kId);
    state = a.get<int32_t>(attr::kState);
    age = a.get<float>(attr::kAge);
    lifetime = a.get<float>(attr::kLifetime);
    mass = a.get<float>(attr::kMass);
    pscale = a.get<float>(attr::kScale);
    alpha = a.get<float>(attr::kAlpha);
    v = a.get<glm::vec3>(attr::kVelocity);
    w = a.get<glm::vec3>(attr::kAngular);
    Cd = a.get<glm::vec3>(attr::kColor);
    force = a.get<glm::vec3>(attr::kForce);
    orient = a.get<glm::vec4>(attr::kOrient);
}

geo::Mesh keepPoints(const geo::Mesh& m, std::span<const uint8_t> keep)
{
    std::vector<geo::Index> order;
    order.reserve(keep.size());
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p) && p < keep.size() && keep[p])
            order.push_back(p);
    geo::Mesh out;
    out.reserve(order.size(), 0, 0, 0);
    for (geo::Index p : order)
        out.addPoint(m.position(p));
    geo::AttributeSet& dst = out.pointAttrs();
    const geo::AttributeSet& src = m.pointAttrs();
    for (size_t l = 0; l < src.layerCount(); ++l)
    {
        const geo::Attribute& s = src.layer(l);
        geo::Attribute& d = dst.addUnset(s.name(), s.type());
        d.setDefaultRaw(s.defaultRaw());
        const size_t stride = s.stride();
        for (size_t k = 0; k < order.size(); ++k)
            std::memcpy(d.raw(k), s.raw(order[k]), stride);
    }
    return out;
}

double random01(uint32_t id, uint32_t seed, uint32_t salt) { return gn::hashToUnit(gn::hash32(id, seed, salt)); }

glm::dvec3 coneDirection(const glm::dvec3& axis, double spread, double u1, double u2)
{
    glm::dvec3 a = glm::length(axis) > 1e-12 ? glm::normalize(axis) : glm::dvec3(0, 1, 0);
    if (spread <= 0.0)
        return a;
    const double cosMax = std::cos(std::min(spread, 3.14159265358979323846));
    const double z = 1.0 - u1 * (1.0 - cosMax);
    const double r = std::sqrt(std::max(0.0, 1.0 - z * z));
    const double phi = u2 * 6.28318530717958647692;
    glm::dvec3 t = std::abs(a.x) < 0.9 ? glm::normalize(glm::cross(a, glm::dvec3(1, 0, 0))) : glm::normalize(glm::cross(a, glm::dvec3(0, 1, 0)));
    glm::dvec3 b = glm::cross(a, t);
    return glm::normalize(a * z + t * (r * std::cos(phi)) + b * (r * std::sin(phi)));
}

glm::dvec3 curlNoise(const glm::dvec3& p, double time, uint32_t seed)
{
    const double s = double(seed % 1024u) * 17.31;
    auto pot = [&](const glm::dvec3& q) {
        return glm::dvec3(gn::tex::gradientNoise4({q.x + s, q.y, q.z, time}), gn::tex::gradientNoise4({q.x + 31.4 + s, q.y + 47.2, q.z + 12.9, time}),
                          gn::tex::gradientNoise4({q.x - 19.7 + s, q.y + 83.1, q.z - 54.3, time}));
    };
    const double e = 1e-3;
    const glm::dvec3 dx(e, 0, 0), dy(0, e, 0), dz(0, 0, e);
    const glm::dvec3 px1 = pot(p + dx), px0 = pot(p - dx), py1 = pot(p + dy), py0 = pot(p - dy), pz1 = pot(p + dz), pz0 = pot(p - dz);
    const double inv = 1.0 / (2.0 * e);
    return {((py1.z - py0.z) - (pz1.y - pz0.y)) * inv, ((pz1.x - pz0.x) - (px1.z - px0.z)) * inv, ((px1.y - px0.y) - (py1.x - py0.x)) * inv};
}

glm::vec4 integrateOrient(const glm::vec4& q, const glm::vec3& w, double dt)
{
    const float angle = glm::length(w) * float(dt);
    if (angle < 1e-9f)
        return q;
    const glm::quat dq = glm::angleAxis(angle, w / glm::length(w));
    const glm::quat cur(q.w, q.x, q.y, q.z);
    const glm::quat next = glm::normalize(dq * cur);
    return {next.x, next.y, next.z, next.w};
}
} // namespace lila::particles
