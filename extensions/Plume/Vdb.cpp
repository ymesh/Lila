// Plume frames to and from OpenVDB: one file per frame with density, temperature, flames and vel grids, the layout
// Unreal's Sparse Volume Textures, Houdini, Blender and EmberGen read and write.

#include "Plume.h"

#include <lila/Paths.h>

#include <glm/gtc/packing.hpp>

#include <openvdb/openvdb.h>

#include <cstdio>
#include <mutex>
#include <regex>

namespace plume
{
namespace
{
/** OpenVDB maps row vectors (index * M), so its matrix holds glm's columns as rows. */
openvdb::math::Mat4d toVdb(const glm::dmat4& m)
{
    openvdb::math::Mat4d out;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out(i, j) = m[i][j];
    return out;
}

glm::dmat4 fromVdb(const openvdb::math::Mat4d& m)
{
    glm::dmat4 out;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out[i][j] = m(i, j);
    return out;
}

void initOnce()
{
    static std::once_flag once;
    std::call_once(once, [] { openvdb::initialize(); });
}

openvdb::FloatGrid::Ptr floatGrid(const Frame& f, const std::vector<uint16_t>& values, const std::string& name, const openvdb::math::Transform::Ptr& xf,
                                  const glm::ivec3& shift)
{
    openvdb::FloatGrid::Ptr grid = openvdb::FloatGrid::create(0.0f);
    grid->setName(name);
    grid->setGridClass(openvdb::GRID_FOG_VOLUME);
    grid->setTransform(xf);
    auto acc = grid->getAccessor();
    for (int k = 0; k < f.size.z; ++k)
        for (int j = 0; j < f.size.y; ++j)
            for (int i = 0; i < f.size.x; ++i)
                if (const float x = glm::unpackHalf1x16(values[f.at(i, j, k)]); x > 1e-5f)
                    acc.setValue(openvdb::Coord(shift.x + i, shift.y + j, shift.z + k), x);
    return grid;
}
} // namespace

std::filesystem::path framePath(const std::string& pattern, int64_t frame)
{
    auto pad = [&](size_t width) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%0*lld", int(width), static_cast<long long>(frame));
        return std::string(buf);
    };
    std::smatch m;
    std::string s = pattern;
    static const std::regex hashes("#+"), houdini("\\$F(\\d?)"), printfStyle("%0?(\\d*)d");
    if (std::regex_search(s, m, hashes))
        return s.replace(size_t(m.position(0)), size_t(m.length(0)), pad(size_t(m.length(0))));
    if (std::regex_search(s, m, houdini))
        return s.replace(size_t(m.position(0)), size_t(m.length(0)), pad(m[1].length() ? size_t(std::stoi(m[1].str())) : 1));
    if (std::regex_search(s, m, printfStyle))
        return s.replace(size_t(m.position(0)), size_t(m.length(0)), pad(m[1].length() ? size_t(std::stoi(m[1].str())) : 1));
    return s;
}

void writeVdb(const std::filesystem::path& file, const Frame& f, const glm::dmat4& domainWorld, const VdbGrids& names)
{
    initOnce();
    openvdb::GridPtrVec grids;
    // Every frame holds every grid, empty ones too, on the whole grid's transform with the crop as an offset into it:
    // Unreal rejects a sequence whose frames differ in either.
    openvdb::math::Transform::Ptr xf = openvdb::math::Transform::createLinearTransform(toVdb(domainWorld * f.lattice()));
    grids.push_back(floatGrid(f, f.density, names.density, xf, f.lo));
    grids.push_back(floatGrid(f, f.temperature, names.temperature, xf, f.lo));
    grids.push_back(floatGrid(f, f.flame, names.flame, xf, f.lo));
    openvdb::Vec3SGrid::Ptr vel = openvdb::Vec3SGrid::create(openvdb::Vec3s(0.0f));
    vel->setName(names.velocity);
    vel->setTransform(xf);
    vel->setVectorType(openvdb::VEC_CONTRAVARIANT_RELATIVE);
    if (!f.velocity.empty())
    {
        auto acc = vel->getAccessor();
        const glm::dmat3 rot(domainWorld);
        for (int k = 0; k < f.size.z; ++k)
            for (int j = 0; j < f.size.y; ++j)
                for (int i = 0; i < f.size.x; ++i)
                {
                    const size_t c = f.at(i, j, k);
                    if (glm::unpackHalf1x16(f.density[c]) <= 1e-5f && glm::unpackHalf1x16(f.temperature[c]) <= 1e-5f)
                        continue;
                    const glm::vec3 v(rot * glm::dvec3(glm::unpackHalf1x16(f.velocity[c * 3]), glm::unpackHalf1x16(f.velocity[c * 3 + 1]),
                                                       glm::unpackHalf1x16(f.velocity[c * 3 + 2])));
                    acc.setValue(openvdb::Coord(f.lo.x + i, f.lo.y + j, f.lo.z + k), openvdb::Vec3s(v.x, v.y, v.z));
                }
    }
    grids.push_back(vel);
    if (file.has_parent_path())
        std::filesystem::create_directories(file.parent_path());
    openvdb::io::File out(lila::paths::toUtf8(file));
    out.setCompression(openvdb::io::COMPRESS_BLOSC);
    out.write(grids);
    out.close();
}

std::shared_ptr<const Frame> readVdb(const std::filesystem::path& file, const VdbGrids& names, double scale)
{
    initOnce();
    openvdb::io::File in(lila::paths::toUtf8(file));
    in.open();
    auto floatNamed = [&](const std::string& name) -> openvdb::FloatGrid::Ptr {
        if (name.empty() || !in.hasGrid(name))
            return nullptr;
        return openvdb::gridPtrCast<openvdb::FloatGrid>(in.readGrid(name));
    };
    openvdb::FloatGrid::Ptr density = floatNamed(names.density), temperature = floatNamed(names.temperature), flame = floatNamed(names.flame);
    // Houdini and Blender name the flame heat or flame.
    if (!flame)
        for (const char* alt : {"flame", "flames", "heat", "fire"})
            if ((flame = floatNamed(alt)))
                break;
    if (!temperature)
        temperature = floatNamed("temperature");
    openvdb::Vec3SGrid::Ptr velocity;
    if (!names.velocity.empty() && in.hasGrid(names.velocity))
        velocity = openvdb::gridPtrCast<openvdb::Vec3SGrid>(in.readGrid(names.velocity));
    in.close();
    openvdb::FloatGrid::Ptr base = density ? density : (flame ? flame : temperature);
    if (!base)
        throw std::runtime_error("no " + names.density + ", " + names.flame + " or " + names.temperature + " grid");

    // Every grid's active box in the base grid's index space.
    openvdb::CoordBBox box;
    const openvdb::math::Transform& xf = base->transform();
    for (const openvdb::FloatGrid::Ptr& g : {density, temperature, flame})
    {
        if (!g)
            continue;
        const openvdb::CoordBBox b = g->evalActiveVoxelBoundingBox();
        if (b.empty())
            continue;
        for (int c = 0; c < 8; ++c)
        {
            const openvdb::Coord corner((c & 1) ? b.max().x() : b.min().x(), (c & 2) ? b.max().y() : b.min().y(), (c & 4) ? b.max().z() : b.min().z());
            const openvdb::Vec3d idx = xf.worldToIndex(g->transform().indexToWorld(corner));
            box.expand(openvdb::Coord(int(std::floor(idx.x() + 0.5)), int(std::floor(idx.y() + 0.5)), int(std::floor(idx.z() + 0.5))));
        }
    }
    auto f = std::make_shared<Frame>();
    glm::dmat4 toCm(scale);
    toCm[3][3] = 1.0;
    f->indexToDomain = toCm * fromVdb(xf.baseMap()->getAffineMap()->getMat4());
    if (box.empty())
        return f;
    const openvdb::Coord lo = box.min(), hi = box.max();
    f->size = {hi.x() - lo.x() + 1, hi.y() - lo.y() + 1, hi.z() - lo.z() + 1};
    if (double(f->size.x) * f->size.y * f->size.z > 64.0e6)
        throw std::runtime_error("the grids are too big to read whole");
    f->dims = f->size;
    f->lo = {lo.x(), lo.y(), lo.z()};
    f->voxel = std::cbrt(std::abs(glm::determinant(glm::dmat3(*f->indexToDomain))));
    const size_t n = f->voxels();
    auto fill = [&](const openvdb::FloatGrid::Ptr& g, std::vector<uint16_t>& out, float& peak) {
        out.assign(n, glm::packHalf1x16(0.0f));
        if (!g)
            return;
        auto acc = g->getConstAccessor();
        const bool same = g->transform() == xf;
        for (int k = 0; k < f->size.z; ++k)
            for (int j = 0; j < f->size.y; ++j)
                for (int i = 0; i < f->size.x; ++i)
                {
                    const openvdb::Coord c(lo.x() + i, lo.y() + j, lo.z() + k);
                    openvdb::Coord at = c;
                    if (!same)
                    {
                        const openvdb::Vec3d idx = g->transform().worldToIndex(xf.indexToWorld(c));
                        at = openvdb::Coord(int(std::floor(idx.x() + 0.5)), int(std::floor(idx.y() + 0.5)), int(std::floor(idx.z() + 0.5)));
                    }
                    const float v = std::max(acc.getValue(at), 0.0f);
                    out[f->at(i, j, k)] = glm::packHalf1x16(v);
                    peak = std::max(peak, v);
                }
    };
    fill(density, f->density, f->peakDensity);
    fill(temperature, f->temperature, f->peakTemperature);
    fill(flame, f->flame, f->peakFlame);
    if (velocity)
    {
        f->velocity.assign(n * 3, glm::packHalf1x16(0.0f));
        auto acc = velocity->getConstAccessor();
        for (int k = 0; k < f->size.z; ++k)
            for (int j = 0; j < f->size.y; ++j)
                for (int i = 0; i < f->size.x; ++i)
                {
                    const openvdb::Vec3d idx = velocity->transform().worldToIndex(xf.indexToWorld(openvdb::Coord(lo.x() + i, lo.y() + j, lo.z() + k)));
                    const openvdb::Vec3s v = acc.getValue(openvdb::Coord(int(std::floor(idx.x() + 0.5)), int(std::floor(idx.y() + 0.5)), int(std::floor(idx.z() + 0.5))));
                    for (int a = 0; a < 3; ++a)
                        f->velocity[f->at(i, j, k) * 3 + a] = glm::packHalf1x16(float(v[a] * scale));
                }
    }
    return f;
}
} // namespace plume
