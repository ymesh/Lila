// Box volumes: a sequence of frames resampled into one atlas per frame, Z slices tiled side by side, for a game engine to
// ray march through a box.

#include "Plume.h"

#include <lila/Tasks.h>

#include <algorithm>
#include <cmath>
#include <fstream>

using namespace lila;

namespace plume
{
namespace
{
/** For each output cell along one axis, the grid voxels whose centres fall in it: [first, end). */
std::vector<glm::ivec2> footprints(int origin, int extent, int cells)
{
    std::vector<glm::ivec2> out(static_cast<size_t>(cells));
    const double f = double(extent) / cells;
    for (int c = 0; c < cells; ++c)
        out[size_t(c)] = {origin + int(std::ceil(c * f - 1e-9)), origin + int(std::ceil((c + 1) * f - 1e-9))};
    return out;
}
} // namespace

int boxColumns(const glm::ivec3& dims)
{
    int best = 1;
    long long bestSide = -1;
    for (int c = 1; c <= dims.z; ++c)
    {
        const long long side = std::max<long long>(1LL * c * dims.x, 1LL * ((dims.z + c - 1) / c) * dims.y);
        if (bestSide < 0 || side < bestSide)
        {
            best = c;
            bestSide = side;
        }
    }
    return best;
}

BoxAtlas writeBoxAtlas(const std::vector<std::shared_ptr<const Frame>>& frames, const glm::dmat4& world, const Look& look, int maxVoxels,
                       const std::filesystem::path& file)
{
    BoxAtlas a;
    glm::ivec3 lo(INT32_MAX), hi(INT32_MIN);
    const Frame* shape = nullptr;
    for (const auto& f : frames)
        if (f->voxels() > 0)
        {
            lo = glm::min(lo, f->lo);
            hi = glm::max(hi, f->lo + f->size);
            a.peakDensity = std::max(a.peakDensity, f->peakDensity);
            shape = shape ? shape : f.get();
        }
    if (!shape)
        throw std::runtime_error("every frame is empty");
    a.peakDensity = std::max(a.peakDensity, 1e-6f);
    const glm::ivec3 extent = hi - lo;
    const double shrink = std::max(1.0, double(std::max({extent.x, extent.y, extent.z})) / std::max(maxVoxels, 1));
    for (int k = 0; k < 3; ++k)
        a.dims[k] = std::clamp(int(std::lround(extent[k] / shrink)), 1, extent[k]);
    a.columns = boxColumns(a.dims);
    a.rows = (a.dims.z + a.columns - 1) / a.columns;
    a.width = a.columns * a.dims.x;
    a.height = a.rows * a.dims.y;
    a.frames = int(frames.size());

    // Voxel centres sit on whole grid coordinates, so the box runs from half a voxel below lo to half a voxel below hi.
    const glm::dmat4 toWorld = world * shape->lattice();
    a.corner = glm::dvec3(toWorld * glm::dvec4(glm::dvec3(lo) - 0.5, 1.0));
    for (int k = 0; k < 3; ++k)
        a.axes[k] = glm::dvec3(toWorld[k]) * double(extent[k]);

    const std::vector<glm::ivec2> fx = footprints(lo.x, extent.x, a.dims.x), fy = footprints(lo.y, extent.y, a.dims.y),
                                  fz = footprints(lo.z, extent.z, a.dims.z);
    if (file.has_parent_path())
        std::filesystem::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    if (!out)
        throw std::runtime_error("can't write " + file.string());
    const size_t layer = size_t(a.width) * a.height * 4;
    std::vector<uint8_t> bytes(layer);
    for (const auto& f : frames)
    {
        progress::checkCancel();
        std::fill(bytes.begin(), bytes.end(), uint8_t(0));
        for (size_t p = 3; p < bytes.size(); p += 4)
            bytes[p] = 255;
        if (f->voxels() > 0)
        {
            const std::vector<float> density = f->decode(f->density);
            std::vector<float> heat = f->decode(look.fireSource == FireSource::Flame ? f->flame : f->temperature);
            if (look.fireSource == FireSource::Temperature)
                for (float& h : heat)
                    h /= look.temperatureRange;
            tbb::parallel_for(0, a.dims.z, [&](int z) {
                const int tx = z % a.columns * a.dims.x, ty = z / a.columns * a.dims.y;
                for (int y = 0; y < a.dims.y; ++y)
                    for (int x = 0; x < a.dims.x; ++x)
                    {
                        // Voxels outside the frame's crop are empty but still count towards the average.
                        const glm::ivec2 rx = fx[size_t(x)], ry = fy[size_t(y)], rz = fz[size_t(z)];
                        const double count = double(rx.y - rx.x) * (ry.y - ry.x) * (rz.y - rz.x);
                        double d = 0.0, h = 0.0;
                        for (int k = std::max(rz.x, f->lo.z); k < std::min(rz.y, f->lo.z + f->size.z); ++k)
                            for (int j = std::max(ry.x, f->lo.y); j < std::min(ry.y, f->lo.y + f->size.y); ++j)
                                for (int i = std::max(rx.x, f->lo.x); i < std::min(rx.y, f->lo.x + f->size.x); ++i)
                                {
                                    const size_t at = f->at(i - f->lo.x, j - f->lo.y, k - f->lo.z);
                                    d += std::max(density[at], 0.0f);
                                    h += std::clamp(heat[at], 0.0f, 1.0f);
                                }
                        // Density as its square root keeps thin smoke from rounding to nothing in 8 bits.
                        const double r = std::sqrt(std::min(d / count / a.peakDensity, 1.0));
                        uint8_t* px = &bytes[(size_t(ty + y) * a.width + size_t(tx + x)) * 4];
                        px[1] = uint8_t(std::lround(std::clamp(h / count, 0.0, 1.0) * 255.0));
                        px[2] = uint8_t(std::lround(r * 255.0));
                    }
            });
        }
        out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    if (!out)
        throw std::runtime_error("can't write " + file.string());
    return a;
}
} // namespace plume
