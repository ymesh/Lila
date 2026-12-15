#pragma once

#include "core/Export.h"

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

/**
 * The learned optimizer behind Lila's NeDO solver (after Zhou et al., "Neural Deformable Optimizer", 2026): a small
 * graph network that reads the gradient of a deformable's incremental potential and proposes a displacement for
 * every vertex. It sees no mass, material or positions, so any energy (cloth, tets, seams, plasticity) can use it.
 * Trained studio-side (tools/nedo); only the weights ship, in resources/models/nedo.lilanet.
 */
namespace lila::nedo
{
/** Gradient, previous gradient and previous update, 3 channels each. */
inline constexpr int kInputs = 9;
/** Partial sums run over blocks of this many vertices, folded in a fixed tree, on the CPU and the GPU alike. */
inline constexpr int kReduceBlock = 256;
inline constexpr float kMinLogScale = -20.f;

/** A dense layer, weights row-major [out][in] as PyTorch stores them. */
struct Linear
{
    int out = 0, in = 0;
    std::vector<float> weight, bias;
};

struct Norm
{
    int width = 0;
    std::vector<float> gamma, beta;
};

struct Block
{
    Norm norm1;
    Linear projection;
    Norm norm2;
    Linear mlp1, mlp2;
};

class LILA_SCENE_API Network
{
public:
    /** Reads a .lilanet file; null, with the reason in error, when it is missing or malformed. */
    static std::unique_ptr<Network> load(const std::filesystem::path& file, std::string* error = nullptr);
    /** Writes the same format (tests, and studios re-packing their own weights). */
    bool save(const std::filesystem::path& file, std::string* error = nullptr) const;

    int width() const { return mWidth; }
    float initialScale() const { return mInitialScale; }

    /** Every parameter in file order, for upload to the GPU. */
    std::vector<float> packed() const;

    Linear encoder1, encoder2;
    std::vector<Block> blocks;
    Norm outputNorm;
    Linear direction1, direction2;
    Linear scale1, scale2;

    int mWidth = 0;
    float mInitialScale = 1e-4f;
};

/** Vertex adjacency in CSR form, each vertex listing itself and its mesh neighbours (the network averages over it). */
struct LILA_SCENE_API Graph
{
    std::vector<int> rowPtr, neighbors;

    /** From undirected edges; duplicate edges are dropped. */
    static Graph fromEdges(int vertexCount, const std::vector<std::array<int, 2>>& edges);
    int vertexCount() const { return rowPtr.empty() ? 0 : int(rowPtr.size()) - 1; }
};

/** What the network carries between iterations and time steps of one object. */
struct LILA_SCENE_API History
{
    std::vector<glm::vec3> lastGradient, lastUpdate;
    glm::vec3 logScale{0.f};

    void reset(int vertexCount, float initialScale);
    bool matches(int vertexCount) const { return int(lastGradient.size()) == vertexCount; }
    /**
     * Records the displacement actually applied (after pins and truncation), which the next iteration reads in place
     * of the one proposed.
     */
    void commit(const std::vector<glm::vec3>& applied);
};

/** Buffers reused across iterations, so a solve allocates once. */
struct Scratch
{
    std::vector<float> hidden, normed, pooled;
    std::vector<glm::vec3> direction;
};

/**
 * One NeDO iteration: from the gradient of the incremental potential at the current state, the proposed displacement
 * of every vertex. Pinned vertices (pinned[i] != 0, or an empty mask for none) read zero and are proposed zero.
 * Updates history.lastGradient and history.logScale; call history.commit() with the displacement actually applied.
 * Deterministic: the reductions run in a fixed order whatever the thread count.
 */
LILA_SCENE_API void propose(const Network& net, const Graph& graph, const std::vector<glm::vec3>& gradient,
                            const std::vector<uint8_t>& pinned, History& history, std::vector<glm::vec3>& update,
                            Scratch& scratch);

/** Sum of values[i] over i, in blocks of kReduceBlock folded pairwise, then the block sums left to right. */
LILA_SCENE_API double fixedSum(const float* values, int count, int stride = 1);

/** The weights that ship in resources/models/nedo.lilanet, read once; null when they are not there. */
LILA_SCENE_API const Network* shipped();
} // namespace lila::nedo
