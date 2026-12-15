#include "particles/ParticleExport.h"
#include "particles/Particles.h"

#include "core/Paths.h"
#include "core/Profile.h"

#include <Alembic/AbcCoreFactory/All.h>
#include <Alembic/AbcCoreOgawa/All.h>
#include <Alembic/AbcGeom/All.h>

#include <glm/gtc/quaternion.hpp>

#include <format>
#include <fstream>
#include <sstream>

namespace lila::particles
{
namespace AbcG = Alembic::AbcGeom;

namespace
{
/** One frame's particles in world space with the attributes the writers need, missing ones at their defaults. */
struct Flat
{
    std::vector<glm::dvec3> P;
    std::vector<int64_t> id;
    std::vector<glm::vec3> v, w, Cd;
    std::vector<glm::vec4> orient;
    std::vector<float> scale, alpha, age, life, mass;
};

Flat flatten(const geo::Mesh& m, const glm::dmat4& world)
{
    Flat f;
    const glm::dmat3 lin(world);
    const glm::dquat turn = glm::quat_cast(lin);
    const geo::AttributeSet& a = m.pointAttrs();
    std::span<const int32_t> ids = a.get<int32_t>(attr::kId);
    std::span<const glm::vec3> v = a.get<glm::vec3>(attr::kVelocity), w = a.get<glm::vec3>(attr::kAngular), cd = a.get<glm::vec3>(attr::kColor);
    std::span<const glm::vec4> orient = a.get<glm::vec4>(attr::kOrient);
    std::span<const float> scale = a.get<float>(attr::kScale), alpha = a.get<float>(attr::kAlpha), age = a.get<float>(attr::kAge),
                           life = a.get<float>(attr::kLifetime), mass = a.get<float>(attr::kMass);
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
    {
        if (!m.pointValid(p))
            continue;
        f.P.push_back(glm::dvec3(world * glm::dvec4(m.position(p), 1.0)));
        f.id.push_back(p < ids.size() ? ids[p] : int64_t(p));
        f.v.push_back(glm::vec3(lin * glm::dvec3(p < v.size() ? v[p] : glm::vec3(0.0f))));
        f.w.push_back(glm::vec3(lin * glm::dvec3(p < w.size() ? w[p] : glm::vec3(0.0f))));
        f.Cd.push_back(p < cd.size() ? cd[p] : glm::vec3(1.0f));
        const glm::vec4 q = p < orient.size() ? orient[p] : glm::vec4(0, 0, 0, 1);
        const glm::dquat r = turn * glm::dquat(q.w, q.x, q.y, q.z);
        f.orient.push_back(glm::vec4(float(r.x), float(r.y), float(r.z), float(r.w)));
        f.scale.push_back(p < scale.size() ? scale[p] : 1.0f);
        f.alpha.push_back(p < alpha.size() ? alpha[p] : 1.0f);
        f.age.push_back(p < age.size() ? age[p] : 0.0f);
        f.life.push_back(p < life.size() ? life[p] : 0.0f);
        f.mass.push_back(p < mass.size() ? mass[p] : 1.0f);
    }
    return f;
}

std::string num(double x) { return std::format("{:.7g}", x); }

/** "attribute.timeSamples = { frame: [values], ... }" with one frame per line. */
template <class F> void samples(std::ostream& o, const std::string& decl, const std::vector<Flat>& frames, int64_t first, F&& value)
{
    o << "        " << decl << ".timeSamples = {\n";
    for (size_t k = 0; k < frames.size(); ++k)
    {
        o << "            " << first + int64_t(k) << ": [";
        const size_t n = frames[k].P.size();
        for (size_t i = 0; i < n; ++i)
        {
            if (i)
                o << ", ";
            o << value(frames[k], i);
        }
        o << "],\n";
    }
    o << "        }\n";
}

std::string vec3(const glm::dvec3& v) { return "(" + num(v.x) + ", " + num(v.y) + ", " + num(v.z) + ")"; }
} // namespace

void writeUsd(const Frames& frames, const fs::path& file, bool instancer)
{
    LILA_ZONE();

    std::vector<Flat> flat;
    flat.reserve(frames.clouds.size());
    for (const auto& c : frames.clouds)
        flat.push_back(flatten(*c, frames.world));
    const int64_t first = frames.first, last = frames.first + int64_t(frames.clouds.size()) - 1;
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream o(file, std::ios::binary);
    if (!o)
        throw std::runtime_error("can't write " + paths::toUtf8(file));
    o << "#usda 1.0\n(\n    defaultPrim = \"Particles\"\n    metersPerUnit = 0.01\n    upAxis = \"Y\"\n";
    o << "    startTimeCode = " << first << "\n    endTimeCode = " << last << "\n    timeCodesPerSecond = " << num(frames.fps)
      << "\n    framesPerSecond = " << num(frames.fps) << "\n    doc = \"Particles from Lila\"\n)\n\n";
    if (!instancer)
    {
        o << "def Points \"Particles\"\n{\n";
        samples(o, "point3f[] points", flat, first, [](const Flat& f, size_t i) { return vec3(f.P[i]); });
    }
    else
    {
        o << "def PointInstancer \"Particles\"\n{\n";
        o << "        rel prototypes = [</Particles/Prototypes/Sphere>]\n";
        samples(o, "point3f[] positions", flat, first, [](const Flat& f, size_t i) { return vec3(f.P[i]); });
        samples(o, "int[] protoIndices", flat, first, [](const Flat&, size_t) { return std::string("0"); });
        samples(o, "quath[] orientations", flat, first, [](const Flat& f, size_t i) {
            const glm::vec4& q = f.orient[i];
            return "(" + num(q.w) + ", " + num(q.x) + ", " + num(q.y) + ", " + num(q.z) + ")";
        });
        samples(o, "float3[] scales", flat, first, [](const Flat& f, size_t i) { return vec3(glm::dvec3(f.scale[i])); });
        samples(o, "vector3f[] angularVelocities", flat, first, [](const Flat& f, size_t i) {
            // USD's angular velocities are degrees per second.
            return vec3(glm::dvec3(f.w[i]) * (180.0 / 3.14159265358979323846));
        });
    }
    samples(o, "int64[] ids", flat, first, [](const Flat& f, size_t i) { return std::to_string(f.id[i]); });
    samples(o, "vector3f[] velocities", flat, first, [](const Flat& f, size_t i) { return vec3(glm::dvec3(f.v[i])); });
    if (!instancer)
        samples(o, "float[] widths", flat, first, [](const Flat& f, size_t i) { return num(2.0 * f.scale[i]); });
    samples(o, "color3f[] primvars:displayColor", flat, first, [](const Flat& f, size_t i) { return vec3(glm::dvec3(f.Cd[i])); });
    o << "        uniform token primvars:displayColor:interpolation = \"vertex\"\n";
    samples(o, "float[] primvars:displayOpacity", flat, first, [](const Flat& f, size_t i) { return num(f.alpha[i]); });
    o << "        uniform token primvars:displayOpacity:interpolation = \"vertex\"\n";
    for (const char* name : {"age", "lifetime", "mass"})
    {
        const std::string n = name;
        samples(o, "float[] primvars:" + n, flat, first, [&](const Flat& f, size_t i) {
            return num(n == "age" ? f.age[i] : n == "lifetime" ? f.life[i] : f.mass[i]);
        });
        o << "        uniform token primvars:" << n << ":interpolation = \"vertex\"\n";
    }
    if (instancer)
        o << "\n    def Scope \"Prototypes\"\n    {\n        def Sphere \"Sphere\"\n        {\n            double radius = 1\n        }\n    }\n";
    o << "}\n";
}

void writeAlembic(const Frames& frames, const fs::path& file)
{
    LILA_ZONE();

    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    AbcG::OArchive archive(Alembic::AbcCoreOgawa::WriteArchive(), paths::toUtf8(file), Alembic::Abc::MetaData(), Alembic::Abc::ErrorHandler::kThrowPolicy);
    const double spf = 1.0 / std::max(1.0, frames.fps);
    const uint32_t ts = archive.addTimeSampling(AbcG::TimeSampling(spf, double(frames.first) * spf));
    AbcG::OPoints points(archive.getTop(), frames.name.empty() ? "Particles" : frames.name, ts);
    AbcG::OPointsSchema& schema = points.getSchema();
    AbcG::OC3fGeomParam cd(schema.getArbGeomParams(), "Cd", false, AbcG::kVaryingScope, 1, ts);
    AbcG::OFloatGeomParam alpha(schema.getArbGeomParams(), "Alpha", false, AbcG::kVaryingScope, 1, ts);
    AbcG::OFloatGeomParam age(schema.getArbGeomParams(), "age", false, AbcG::kVaryingScope, 1, ts);
    AbcG::OQuatfGeomParam orient(schema.getArbGeomParams(), "orient", false, AbcG::kVaryingScope, 1, ts);
    for (const auto& c : frames.clouds)
    {
        const Flat f = flatten(*c, frames.world);
        std::vector<Imath::V3f> P(f.P.size()), v(f.P.size());
        std::vector<uint64_t> ids(f.P.size());
        std::vector<float> widths(f.P.size());
        std::vector<Imath::C3f> col(f.P.size());
        std::vector<Imath::Quatf> rot(f.P.size());
        for (size_t i = 0; i < f.P.size(); ++i)
        {
            P[i] = Imath::V3f(float(f.P[i].x), float(f.P[i].y), float(f.P[i].z));
            v[i] = Imath::V3f(f.v[i].x, f.v[i].y, f.v[i].z);
            ids[i] = uint64_t(f.id[i]);
            widths[i] = 2.0f * f.scale[i];
            col[i] = Imath::C3f(f.Cd[i].r, f.Cd[i].g, f.Cd[i].b);
            rot[i] = Imath::Quatf(f.orient[i].w, f.orient[i].x, f.orient[i].y, f.orient[i].z);
        }
        AbcG::OFloatGeomParam::Sample w(AbcG::FloatArraySample(widths), AbcG::kVaryingScope);
        AbcG::OPointsSchema::Sample sample(AbcG::P3fArraySample(P), AbcG::UInt64ArraySample(ids), AbcG::V3fArraySample(v), w);
        schema.set(sample);
        cd.set(AbcG::OC3fGeomParam::Sample(AbcG::C3fArraySample(col), AbcG::kVaryingScope));
        alpha.set(AbcG::OFloatGeomParam::Sample(AbcG::FloatArraySample(f.alpha), AbcG::kVaryingScope));
        age.set(AbcG::OFloatGeomParam::Sample(AbcG::FloatArraySample(f.age), AbcG::kVaryingScope));
        orient.set(AbcG::OQuatfGeomParam::Sample(AbcG::QuatfArraySample(rot), AbcG::kVaryingScope));
    }
}

std::vector<ReadFrame> readUsd(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in)
        throw std::runtime_error("can't read " + paths::toUtf8(file));
    std::vector<ReadFrame> out;
    std::map<int64_t, size_t> at;
    std::string line, block;
    auto frameOf = [&](int64_t t) -> ReadFrame& {
        auto it = at.find(t);
        if (it != at.end())
            return out[it->second];
        at[t] = out.size();
        out.push_back({double(t), {}, {}});
        return out.back();
    };
    while (std::getline(in, line))
    {
        if (line.find(".timeSamples = {") != std::string::npos)
        {
            block = line.find(" points.") != std::string::npos || line.find(" positions.") != std::string::npos ? "P"
                    : line.find(" ids.") != std::string::npos                                                      ? "id"
                                                                                                                    : "";
            continue;
        }
        const size_t colon = line.find(": [");
        if (block.empty() || colon == std::string::npos)
            continue;
        ReadFrame& f = frameOf(std::stoll(line.substr(0, colon)));
        std::string body = line.substr(colon + 3, line.rfind(']') - colon - 3);
        if (block == "P")
        {
            for (char& ch : body)
                if (ch == '(' || ch == ')' || ch == ',')
                    ch = ' ';
            std::istringstream s(body);
            glm::dvec3 p;
            while (s >> p.x >> p.y >> p.z)
                f.positions.push_back(p);
        }
        else
        {
            for (char& ch : body)
                if (ch == ',')
                    ch = ' ';
            std::istringstream s(body);
            int64_t id;
            while (s >> id)
                f.ids.push_back(id);
        }
    }
    return out;
}

std::vector<ReadFrame> readAlembic(const fs::path& file)
{
    Alembic::AbcCoreFactory::IFactory factory;
    AbcG::IArchive archive = factory.getArchive(paths::toUtf8(file));
    if (!archive.valid())
        throw std::runtime_error("can't read " + paths::toUtf8(file));
    AbcG::IObject top = archive.getTop();
    for (size_t c = 0; c < top.getNumChildren(); ++c)
    {
        if (!AbcG::IPoints::matches(top.getChildHeader(c)))
            continue;
        AbcG::IPoints points(top, top.getChildHeader(c).getName());
        AbcG::IPointsSchema& schema = points.getSchema();
        std::vector<ReadFrame> out;
        for (size_t k = 0; k < schema.getNumSamples(); ++k)
        {
            AbcG::IPointsSchema::Sample s;
            schema.get(s, AbcG::ISampleSelector(int64_t(k)));
            ReadFrame f;
            f.time = schema.getTimeSampling()->getSampleTime(k);
            for (size_t i = 0; i < s.getPositions()->size(); ++i)
            {
                const Imath::V3f& p = (*s.getPositions())[i];
                f.positions.push_back({p.x, p.y, p.z});
            }
            for (size_t i = 0; i < s.getIds()->size(); ++i)
                f.ids.push_back(int64_t((*s.getIds())[i]));
            out.push_back(std::move(f));
        }
        return out;
    }
    throw std::runtime_error(paths::toUtf8(file) + " holds no points");
}
} // namespace lila::particles
