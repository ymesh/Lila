#pragma once

#include "core/Dds.h"
#include "render/RenderMesh.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace lila::render
{
struct FrameState;

/**
 * Texture streaming: which mip levels of each streamed texture (TextureImage::stream) the viewports need, and the reads
 * that bring them in. A level is wanted when a draw using the texture shows it at about one texel per pixel: the draw's
 * nearest point, the mesh's UV density and the texture's size give the level. The finest wanted level over every
 * viewport and recent frame, coarsened all together while the total would pass the pool (/texture/poolMB, else a third
 * of the GPU's memory budget), is what the renderer keeps resident. Reads run on two worker threads; the renderer
 * uploads what they finish. Render thread only, apart from the workers.
 */
namespace streaming
{
/** Levels of a streamed texture read from its file, from `level` down to 1x1. */
struct Loaded
{
    uint64_t key = 0;
    int level = 0;
    dds::File file;
    bool ok = false;
};

/** Bytes a streamed texture takes with levels from `level` down resident. */
LILA_UI_API size_t residentBytes(const TextureImage& t, int level);
/** The level whose largest side is at most `size` texels: the tail kept from first use. */
LILA_UI_API int tailLevel(const TextureImage& t, int size);
/** Reads levels from `level` down; ok false when the file is gone or damaged. */
LILA_UI_API Loaded read(const TextureImage& t, int level);

/**
 * The level of a texture size texels across that a surface shows at texelsPerPixel of its UV square per pixel: 0 when
 * it fills the screen at one texel per pixel or closer, coarser as it shrinks.
 */
LILA_UI_API int levelFor(double texelsPerPixel);

/**
 * The UV square's share of a pixel for each streamed map in s's shaded draws, by texture key: the smallest over the
 * draws (nearest, densest) that are on screen. viewportHeight in pixels. Instanced draws use their nearest placement.
 */
LILA_UI_API void neededDensity(const FrameState& s, int viewportHeight, std::unordered_map<uint64_t, float>& uvDensityCache,
                               const std::function<void(const TexturePtr&, double uvPerPixel)>& visit);

/** UV units per object-space unit over the mesh's triangles; 0 when it has no UVs or no area. */
LILA_UI_API float uvDensity(const RenderMesh& mesh);

/** Lets dds::encode compress large levels on the GPU (bc_encode.slang) when the renderer runs and /texture/gpuCompress is on. Once. */
LILA_UI_API void installGpuEncoder();

class Loader
{
public:
    Loader();
    ~Loader();
    Loader(const Loader&) = delete;
    Loader& operator=(const Loader&) = delete;

    /** Queues a read of t's levels from `level`; a newer request for the same key replaces one not yet started. */
    void request(const TexturePtr& t, int level);
    /** Reads finished since the last call. */
    std::vector<Loaded> take();
    /** Reads queued or running. */
    size_t pending() const;

private:
    void run();

    mutable std::mutex mMutex;
    std::condition_variable mWake;
    std::deque<std::pair<TexturePtr, int>> mQueue;
    std::vector<Loaded> mDone;
    size_t mRunning = 0;
    bool mStop = false;
    std::vector<std::thread> mThreads;
};
} // namespace streaming
} // namespace lila::render
